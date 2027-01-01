#include "semantics/waiting_arm.h"
#include "semantics/fold_constants.h"
#include "parser/literal_value.h"

#include "diagnostics/diagnostics.h"
#include "ir/argument_objects.h"
#include "ir/constant_evaluator.h"
#include "ir/ir.h"
#include "ir/softfloat.h"
#include "semantics/apply_ctad.h"
#include "semantics/ast_helpers.h"
#include "semantics/bind_capture_types.h"
#include "semantics/ast_layout.h"
#include "semantics/aggregate.h"
#include "semantics/builtin_kinds.h"
#include "semantics/canonical_name.h"
#include "semantics/constraint.h"
#include "semantics/constraint_values.h"
#include "semantics/declaration.h"
#include "semantics/deduce.h"
#include "semantics/fold_variable_templates.h"
#include "semantics/instantiate.h"
#include "semantics/intrinsics.h"
#include "semantics/lookup.h"
#include "semantics/scope.h"
#include "semantics/scope_predicates.h"
#include "semantics/specialize.h"
#include "semantics/substitute.h"
#include "semantics/symbol_table.h"
#include "semantics/value_category.h"
#include "semantics/overload.h"
#include "semantics/overload_internal.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace semantics {

bool is_call_operator_of_a_stateless_closure(const Declaration& d) {
    const Scope* const s = d.owning_scope;
    const Declaration* const cls = s && s->kind == ScopeKind::Class ? s->owning_decl : nullptr;
    if (d.kind != DeclKind::Function || !cls || cls->name.substr(0, 9) != "__lambda_" || !cls->ast_node
        || cls->ast_node->kind != NodeKind::ClassDecl) return false;
    for (const auto& c : cls->ast_node->children)
        if (c && c->kind == NodeKind::ClassBody)
            return std::none_of(c->children.begin(), c->children.end(),
                                [](const NodePtr& m) { return m && m->kind == NodeKind::VarDecl; });
    return false;
}

namespace {

// `Ordering` (#1683) is a comparison-category VALUE — what a built-in
// `<=>` over integral constants yields ([expr.spaceship]/5): `int_val`
// is the named constant's exposition-only value, READ from the
// category class's own definition of that constant (`strong_ordering::
// less{-1}` in the program's <compare>), `bool_val` whether it is
// ordered (a `partial_ordering` initializer's second element). It only
// ever reaches a comparison with literal 0 ([cmp.categories.pre]/3);
// nothing else consumes it, so it never folds to a literal itself.
//
// #1839 — an `Int` carries its TYPE after the integral promotions
// ([conv.prom]): an integer kind an integral prvalue can have once
// promoted (`int`, `unsigned int`, `long`, … — T2, #2300: a
// `target::IntKind`, its width and signedness asked of the compilation's
// target, never assumed). `int_val` holds the value NORMALISED to that
// kind: sign-extended for a signed kind, zero-extended otherwise, a value
// of a 64-bit unsigned kind as its bit pattern (so `~0ull` is stored as
// -1 and READ as 2^64-1 — never compare two `int_val`s without
// `common_type`). The usual arithmetic conversions ([expr.arith.conv])
// pick the operation's type, so `~0u > 1u` is true, `-1 < 1u` false and
// `0u - 1u` wraps at the width of `unsigned int`. A kind wider than the
// folder's `int64_t` (`__int128`) is never folded (`int_of` answers no
// value).
using target::IntKind;

//
// `Real`, `Address` and `Object` are the values of the other types, in `held`.
struct HeldValue;
struct FoldedValue {
    enum Kind { None, Int, Bool, Ordering, Real, Address, Object };
    Kind kind = None;
    std::int64_t int_val = 0;
    bool bool_val = false;
    IntKind ity = IntKind::Int;
    std::shared_ptr<const HeldValue> held = nullptr;
    bool of_a_temporary = false;   // of a parameter `T&&`: no other name reaches the object, which may change
};

// A proven subobject of a constexpr aggregate with explicit positional
// braces. Unsupported constructors, unions, bases, omitted clauses and brace
// elision remain for the typed evaluator; never guess an initializer's index.
// #3339 — or an object a constexpr constructor made (`constructed_object`):
// `init` is then `built`, a list with one literal per data member, null for
// a member whose value is not known here.
struct ConstantSubobject {
    const Node* type = nullptr;
    const Node* init = nullptr;
    std::shared_ptr<const Node> built = nullptr;
    std::shared_ptr<const Node> made_type = nullptr;   // what `type` is a part of, where no declaration holds it
    std::shared_ptr<const ConstantSubobject> complete = nullptr;   // of a base: the object that it is a part of
};

struct FloatConst {
    KeywordId kw = KeywordId::Invalid;   // the type: BuiltinType keyword
    bool is_long = false;                //   + its `long` (long double)
    target::FloatKind kind = target::FloatKind::Double;
    ir::SoftFloat v;                     // in the EVALUATION format of `kind`
};

struct HeldValue {
    FloatConst real{};
    // Where the object is, `x`, `x.m`, `a[2]` or `"text"` over names of constants alone; null where nothing names it.
    std::shared_ptr<const Node> designated = nullptr;
    // Object: itself. Address: what it points to, or the array with the element `index`; neither for a null pointer.
    ConstantSubobject object{};
    std::int64_t index = -1;
};

FoldedValue real_of(const FloatConst& c) {
    FoldedValue r;
    r.kind = FoldedValue::Real;
    r.held = std::make_shared<const HeldValue>(HeldValue{c});
    return r;
}
FoldedValue address_of(std::shared_ptr<const Node> designated, ConstantSubobject object = {}, std::int64_t index = -1) {
    FoldedValue r;
    r.kind = FoldedValue::Address;
    r.held = std::make_shared<const HeldValue>(HeldValue{{}, std::move(designated), std::move(object), index});
    return r;
}
FoldedValue object_value(ConstantSubobject o, std::shared_ptr<const Node> designated = nullptr) {
    FoldedValue r;
    if (!o.type || !o.init) return r;
    r.kind = FoldedValue::Object;
    r.held = std::make_shared<const HeldValue>(HeldValue{{}, std::move(designated), std::move(o)});
    return r;
}

bool ity_unsigned(const target::TargetInfo& ti, IntKind t) { return !int_is_signed(t, ti); }
unsigned ity_bits(const target::TargetInfo& ti, IntKind t) { return int_width(t, ti); }

// A value of a 64-bit unsigned kind above INT64_MAX, stored as its bits.
bool is_u64_pattern(const target::TargetInfo& ti, const FoldedValue& v) {
    return v.kind == FoldedValue::Int && ity_unsigned(ti, v.ity)
        && ity_bits(ti, v.ity) >= 64 && v.int_val < 0;
}

// `v` converted to `t` ([conv.integral]/3: modulo 2^N).
std::int64_t normalise_to(const target::TargetInfo& ti, std::int64_t v, IntKind t) {
    return convert_to_int_kind(v, t, ti);
}

// (Of a kind of 128 bits the values that 64 signed bits hold are carried, any other is unknown.)
FoldedValue int_of(const target::TargetInfo& ti, std::int64_t v, IntKind t) {
    if (!int_kind_fits_folder(t, ti) && (ity_bits(ti, t) != 128 || (v < 0 && ity_unsigned(ti, t)))) return {};
    FoldedValue r;
    r.kind = FoldedValue::Int;
    r.int_val = normalise_to(ti, v, t);
    r.ity = t;
    return r;
}

ir::Wide exact_value(const target::TargetInfo& ti, const FoldedValue& v) {
    return is_u64_pattern(ti, v) ? ir::Wide::from_u64(static_cast<std::uint64_t>(v.int_val)) : ir::Wide::from_i64(v.int_val);
}

bool is_wide(const target::TargetInfo& ti, IntKind t) { return ity_bits(ti, t) > 64; }

// The value `exact` of a kind of 128 bits.
FoldedValue wide_of(const target::TargetInfo& ti, ir::Wide exact, IntKind t) {
    return ir::Wide::from_i64(exact.low_i64()) == exact ? int_of(ti, exact.low_i64(), t) : FoldedValue{};
}

// An integer converted to `t` ([conv.integral]/3), a kind of 128 bits too.
FoldedValue converted_to(const target::TargetInfo& ti, const FoldedValue& v, IntKind t) {
    return is_wide(ti, t) ? wide_of(ti, exact_value(ti, v), t) : int_of(ti, v.int_val, t);
}

// #2319 (#2300 T5) — the result of a SIGNED operation whose exact value
// `exact` does not fit `t` is undefined ([expr.pre]/4), so the expression
// is not a constant expression ([expr.const]/5.8): the folder declines
// (an empty FoldedValue) rather than wrap it. A context that needs the
// constant then reaches the executor's constant evaluation, which
// diagnoses the overflow; one that does not keeps the run-time wrap.
// `exact` is computed in the 128-bit carrier, where an operation of two
// 64-bit operands cannot itself overflow.
FoldedValue signed_exact(const target::TargetInfo& ti, ir::Wide exact,
                         IntKind t) {
    const unsigned bits = ti.int_rep(t).width_bits;
    if (ir::wide_wrap(exact, bits, true) != exact) return {};
    if (is_wide(ti, t)) return wide_of(ti, exact, t);
    return int_of(ti, exact.low_i64(), t);
}

// [expr.arith.conv]/1.5 — the ONE rule (builtin_kinds.h).
IntKind common_type(const target::TargetInfo& ti, IntKind a, IntKind b) {
    return usual_arithmetic_int_kind(a, b, ti);
}

// A bool used as an integer promotes to `int` ([conv.prom]/6).
FoldedValue bool_as_int(bool b) {
    FoldedValue r;
    r.kind = FoldedValue::Int;
    r.int_val = b ? 1 : 0;
    r.ity = IntKind::Int;   // `int` exists on every target
    return r;
}

// Defined next to the cast leg below.
IntKind promoted_ity(const target::TargetInfo& ti, const Node& t);
const Node* nttp_param_builtin(const Node& type);
std::int64_t narrow_to_builtin(const target::TargetInfo& ti, std::int64_t v, const Node& t);
const Node* through_pinned_aliases(const Node* t);
bool is_scoped_enum(const Node& ed);

// Which enumerators the NAME leg folds. The KEY spelling
// (`try_fold_constant`, run on template arguments) folds only an
// enumerator of an enum declared inside a template: a namespace-scope
// enumerator already names ONE value program-wide, and folding it
// re-spells an existing key (#1040 — see `fold_enumerator`). A VALUE
// question (`enumerator_value`, `enum_underlying_type`: what the
// program computes with the enumerator) folds every enumerator.
enum class EnumLeg : std::uint8_t { PerInstanceOnly, Any };

// The fold's context. `leg` as above. While an enumerator-list is
// being folded, `siblings` / `sibling_vals` are that list and the
// values already computed for its first `declared` entries: an
// UNQUALIFIED name spelled like one of those enumerators names it
// ([basic.scope.pdecl]/3 — an enumerator is declared right after its
// definition, and no scope can sit between the list and the
// initialiser), whatever pin — or none — the name carries (an instance
// copy's sibling is pinned to the PRIMARY's twin, whose `sizeof(T)`
// does not fold).
bool arity_admits(const Node& fn, std::size_t nargs);

struct EvalCtx {
    // T2 (#2300) — the target every width / signedness / promotion
    // question of this fold is asked of. Required: there is no default
    // target, so a context can only be built FROM one.
    explicit EvalCtx(const target::TargetInfo& t) : ti(&t) {}
    const target::TargetInfo* ti;
    EnumLeg leg = EnumLeg::PerInstanceOnly;
    const SizeofQuery* sizeof_query = nullptr;
    const SelectedDefinitionQuery* selected_definition = nullptr;
    SymbolTable* symbols = nullptr;   // where members and constructors are selected; null: they are not
    // The expression is of a template's instance: argument-dependent lookup of an operator
    // sees what is declared up to there ([temp.dep.candidate]).
    bool substituted = false;
    Scope* call_scope = nullptr;   // where a call in the evaluated body stands
    const std::vector<const Node*>* siblings = nullptr;
    const std::vector<FoldedValue>* sibling_vals = nullptr;
    std::size_t declared = 0;
    // #2893 — the EnumDecl whose list `siblings` is (fixed or not decides
    // an enumerator's type before the closing brace, [dcl.enum]/5).
    const Node* enum_decl = nullptr;
    // #1683 — the global scope, where `std::strong_ordering` is looked
    // up for a built-in `<=>`. Known only below a comparison the
    // resolver PINNED to an operator function (the category's friend
    // `operator<(strong_ordering, int)`): that pin is the proof that
    // <compare> declared the class, and its Declaration's scope chain
    // reaches the root. Null elsewhere, and a `<=>` then does not fold.
    const Scope* root = nullptr;
    // #2945 — the frame of the constexpr function whose body is being
    // folded: each parameter bound to its argument's value converted to
    // the parameter's type, then each local declared so far (declaring
    // ParamDecl / VarDecl node, value; the latest declaration last).
    const std::vector<std::pair<const Node*, FoldedValue>>* params = nullptr;
    // #2711 — the object a constexpr MEMBER function or a constructor being folded was
    // called on (`lv.size()`), as `constant_subobject` proves it. Its
    // non-static data members are what the body's unqualified member names
    // read. Null elsewhere.
    FoldedValue* self = nullptr;
    // The call that is evaluated once, and what it leaves of the object it is called on.
    struct CallEffect {
        const Node* call = nullptr;
        FoldedValue object{};
        bool changed = false;
    };
    CallEffect* effect = nullptr;
    // Operands that have been evaluated, and their values: no second evaluation of a call in a call.
    struct Known {
        const Node* expr = nullptr;
        const FoldedValue* value = nullptr;
        const Known* next = nullptr;
    };
    const Known* known = nullptr;
    const Node* returns = nullptr;   // the declared type of what the function returns
    // The class of the complete object of `this`, for the virtual functions
    // that the body calls. Null where it is not known.
    const Declaration* this_class = nullptr;
};

// The object of `this`; null where there is none.
const ConstantSubobject* this_object(const EvalCtx& ctx) {
    return ctx.self && ctx.self->kind == FoldedValue::Object ? &ctx.self->held->object : nullptr;
}

// The same questions about an initializer or a function that stands elsewhere: no frame, no object.
EvalCtx outside(const EvalCtx& ctx, Scope* written_in = nullptr) {
    EvalCtx out(*ctx.ti);
    out.leg = ctx.leg;
    out.sizeof_query = ctx.sizeof_query;
    out.selected_definition = ctx.selected_definition;
    out.symbols = ctx.symbols;
    out.call_scope = written_in;
    return out;
}

// `depth` guards the #1186 constant-variable splice below against a
// resolution cycle (`constexpr int a = b; constexpr int b = a;`); every
// other leg passes it through untouched.
FoldedValue eval(const Node& expr, int depth, const EvalCtx& ctx);

// The value of `e` where it is an operand that has been evaluated.
const FoldedValue* known_value(const Node& e, const EvalCtx& ctx) {
    for (const EvalCtx::Known* k = ctx.known; k; k = k->next) if (k->expr == &e) return k->value;
    return nullptr;
}

// The floating values, computed by the soft engine (defined at the end of this file). Without a value where the
// operation has none ([expr.pre]/4).
FoldedValue real_value(const Node& literal, const target::TargetInfo& ti);
FoldedValue real_converted(const FoldedValue& v, const Node& type, const target::TargetInfo& ti);
FoldedValue real_operation(PunctuatorId op, const FoldedValue& l, const FoldedValue& r, const target::TargetInfo& ti);
FoldedValue real_negated(const FoldedValue& v);
FoldedValue real_rounded(const FoldedValue& v, const target::TargetInfo& ti);
FoldedValue real_as_integral(const FoldedValue& v, const Node& type, const target::TargetInfo& ti);
bool real_is_zero(const FoldedValue& v);
NodePtr real_literal(const FoldedValue& v, const Node& src, const target::TargetInfo& ti);

bool is_null_address(const FoldedValue& v) {
    return v.kind == FoldedValue::Address && !v.held->designated && !v.held->object.init;
}

// `v`, a number or a pointer, converted to `bool` ([conv.bool]).
FoldedValue as_bool(const FoldedValue& v) {
    switch (v.kind) {
        case FoldedValue::Bool:    return v;
        case FoldedValue::Int:     return {FoldedValue::Bool, 0, v.int_val != 0};
        case FoldedValue::Real:    return {FoldedValue::Bool, 0, !real_is_zero(v)};   // a NaN too
        case FoldedValue::Address: return {FoldedValue::Bool, 0, !is_null_address(v)};
        default:                   return {};
    }
}

// The constant pointer `e` converted to `bool`, where no more is known of it than that.
FoldedValue pointer_operand_as_bool(const target::TargetInfo& ti, const Node* to, const Node& e) {
    const Node* const type = to ? nttp_param_builtin(*to) : nullptr;
    if (!type || type->keyword_id != KeywordId::Bool) return {};
    const std::optional<bool> set = canonical::pointer_constant_is_set(e, ti);
    return set ? FoldedValue{FoldedValue::Bool, 0, *set} : FoldedValue{};
}

// `e` as a condition or an operand of `!`, `&&`, `||`: converted to `bool`
// when it is a floating constant or a constant pointer ([conv.bool]).
FoldedValue eval_condition(const Node& e, int depth, const EvalCtx& ctx) {
    const FoldedValue v = eval(e, depth, ctx);
    if (v.kind == FoldedValue::Real || v.kind == FoldedValue::Address) return as_bool(v);
    if (v.kind != FoldedValue::None) return v;
    static const Node bool_type = [] {
        Node n;
        n.kind = NodeKind::BuiltinType;
        n.keyword_id = KeywordId::Bool;
        return n;
    }();
    return pointer_operand_as_bool(*ctx.ti, &bool_type, e);
}

// Defined further down (next to the backend fold, which is its other
// caller): the initializer of the constant object a name denotes, or
// null when the name is anything else. ONE definition — the AST fold
// below and `lower_for_fold` must agree on what "a constant object" is.
const Node* constant_var_initializer(const Node& name);
const Node* auto_constant_initializer(const Node& name);
const Node* constant_function_pointer(const Node& name);
bool integral_as_written(const Node& init, const EvalCtx& ctx);
std::optional<IntKind> call_result_kind(const Node& expr, const EvalCtx& ctx);
const Node* return_type_of_lambda(const Node& lambda);

// #1683 — the named constant `std::<category>::<name>` as a FoldedValue
// Ordering, read from its defining declaration's initializer (`less{-1}`
// / `unordered{0, false}`), never a hard-coded value. None when the
// class, the constant or a foldable initializer is missing.
FoldedValue category_constant(const target::TargetInfo& ti, const Scope* root, std::string_view category,
                              std::string_view name) {
    auto member = [](const Scope* s, std::string_view nm,
                     DeclKind want) -> const Declaration* {
        if (!s) return nullptr;
        const auto* hit = s->find_direct(nm);
        if (!hit) return nullptr;
        for (const Declaration* d : *hit) {
            if (d && d->kind == want) return d;
        }
        return nullptr;
    };
    const Declaration* ns = member(root, "std", DeclKind::Namespace);
    const Declaration* cls = member(ns ? ns->introduced_scope : nullptr,
                                    category, DeclKind::Type);
    const Declaration* c = member(cls ? cls->introduced_scope : nullptr,
                                  name, DeclKind::Variable);
    const Node* var = c ? c->ast_node.get() : nullptr;
    if (!var || var->kind != NodeKind::VarDecl || var->children.size() < 3
        || !var->children[2]) {
        return {};
    }
    const Node& init = *var->children[2];
    if (init.kind != NodeKind::InitList || init.children.empty()
        || !init.children[0]) {
        return {};
    }
    const FoldedValue v = eval(*init.children[0], 0, EvalCtx(ti));
    if (v.kind != FoldedValue::Int) return {};
    bool ordered = true;
    if (init.children.size() > 1 && init.children[1]) {
        const FoldedValue o = eval(*init.children[1], 0, EvalCtx(ti));
        if (o.kind != FoldedValue::Bool) return {};
        ordered = o.bool_val;
    }
    return {FoldedValue::Ordering, v.int_val, ordered};
}

// #1683 — a comparison-category value against literal 0
// ([cmp.categories.pre]/3, [cmp.partialord]/4): an ordered value
// compares its exposition-only value with 0; an unordered one is
// unequal to 0 and neither less nor greater. `cat_on_left` says which
// side the category value was on (`0 > c` is `c < 0`).
FoldedValue compare_category_with_zero(PunctuatorId op,
                                       const FoldedValue& c,
                                       bool cat_on_left) {
    const std::int64_t v = c.int_val;
    if (!cat_on_left) {
        switch (op) {
            case PunctuatorId::Less:         op = PunctuatorId::Greater; break;
            case PunctuatorId::Greater:      op = PunctuatorId::Less; break;
            case PunctuatorId::LessEqual:    op = PunctuatorId::GreaterEqual; break;
            case PunctuatorId::GreaterEqual: op = PunctuatorId::LessEqual; break;
            default: break;
        }
    }
    const bool ord = c.bool_val;
    switch (op) {
        case PunctuatorId::Equal:        return {FoldedValue::Bool, 0, ord && v == 0};
        case PunctuatorId::NotEqual:     return {FoldedValue::Bool, 0, !(ord && v == 0)};
        case PunctuatorId::Less:         return {FoldedValue::Bool, 0, ord && v < 0};
        case PunctuatorId::LessEqual:    return {FoldedValue::Bool, 0, ord && v <= 0};
        case PunctuatorId::Greater:      return {FoldedValue::Bool, 0, ord && v > 0};
        case PunctuatorId::GreaterEqual: return {FoldedValue::Bool, 0, ord && v >= 0};
        default: return {};
    }
}

// `l OP r` in the common type `t` of 128 bits; no shift.
FoldedValue eval_wide_binary(const target::TargetInfo& ti, PunctuatorId op, const FoldedValue& l, const FoldedValue& r,
                             IntKind t) {
    const ir::Wide lw = exact_value(ti, l), rw = exact_value(ti, r);
    // (`-1` is 2^128 - 1 there.)
    if (ity_unsigned(ti, t) && (ir::wide_slt(lw, ir::Wide{}) || ir::wide_slt(rw, ir::Wide{}))) return {};
    const auto truth = [](bool b) { return FoldedValue{FoldedValue::Bool, 0, b}; };
    switch (op) {
        case PunctuatorId::Plus:         return wide_of(ti, ir::wide_add(lw, rw), t);
        case PunctuatorId::Minus:        return wide_of(ti, ir::wide_sub(lw, rw), t);
        case PunctuatorId::Less:         return truth(ir::wide_slt(lw, rw));
        case PunctuatorId::LessEqual:    return truth(!ir::wide_slt(rw, lw));
        case PunctuatorId::Greater:      return truth(ir::wide_slt(rw, lw));
        case PunctuatorId::GreaterEqual: return truth(!ir::wide_slt(lw, rw));
        case PunctuatorId::Equal:        return truth(lw == rw);
        case PunctuatorId::NotEqual:     return truth(lw != rw);
        default: break;
    }
    const std::int64_t li = l.int_val, ri = r.int_val;
    if (is_u64_pattern(ti, l) || is_u64_pattern(ti, r)) return {};
    switch (op) {
        case PunctuatorId::Star:    return wide_of(ti, ir::wide_mul(lw, rw), t);
        case PunctuatorId::Slash:
            return ri == 0 ? FoldedValue{} : ri == -1 ? wide_of(ti, ir::wide_neg(lw), t) : int_of(ti, li / ri, t);
        case PunctuatorId::Percent: return ri == 0 ? FoldedValue{} : int_of(ti, ri == -1 ? 0 : li % ri, t);
        case PunctuatorId::Amp:     return int_of(ti, li & ri, t);
        case PunctuatorId::Pipe:    return int_of(ti, li | ri, t);
        case PunctuatorId::Caret:   return int_of(ti, li ^ ri, t);
        default: return {};
    }
}

FoldedValue eval_binary(const target::TargetInfo& ti, const Node& expr, const FoldedValue& l,
                          const FoldedValue& r) {
    // #1683 — `c OP 0` / `0 OP c` for a category value `c`. The other
    // operand must be the literal-zero constant; any other value has
    // no such comparison.
    if (l.kind == FoldedValue::Ordering && r.kind == FoldedValue::Int
        && r.int_val == 0) {
        return compare_category_with_zero(expr.punct_id, l, true);
    }
    if (r.kind == FoldedValue::Ordering && l.kind == FoldedValue::Int
        && l.int_val == 0) {
        return compare_category_with_zero(expr.punct_id, r, false);
    }
    // #1833 — a `bool` operand next to an integer (`bool(300) == 1`,
    // `true + 1`) is promoted to `int` ([conv.prom]/6); `&&` / `||`
    // convert both operands to `bool` instead ([expr.log.and]/1).
    const bool logical = expr.punct_id == PunctuatorId::LogicalAnd
        || expr.punct_id == PunctuatorId::LogicalOr;
    if ((l.kind == FoldedValue::Int || l.kind == FoldedValue::Bool)
        && (r.kind == FoldedValue::Int || r.kind == FoldedValue::Bool)
        && (l.kind != r.kind || (logical && l.kind == FoldedValue::Int))) {
        if (logical) {
            const bool lb = l.kind == FoldedValue::Bool ? l.bool_val
                                                        : l.int_val != 0;
            const bool rb = r.kind == FoldedValue::Bool ? r.bool_val
                                                        : r.int_val != 0;
            return {FoldedValue::Bool, 0,
                    expr.punct_id == PunctuatorId::LogicalAnd ? (lb && rb)
                                                              : (lb || rb)};
        }
        return eval_binary(ti, 
            expr, l.kind == FoldedValue::Bool ? bool_as_int(l.bool_val) : l,
            r.kind == FoldedValue::Bool ? bool_as_int(r.bool_val) : r);
    }
    if (l.kind == FoldedValue::Int && r.kind == FoldedValue::Int) {
        // #1839 — shifts: the result has the PROMOTED LEFT operand's
        // type ([expr.shift]/1); a negative count or one not below the
        // width is undefined, so no value.
        if (expr.punct_id == PunctuatorId::LeftShift
            || expr.punct_id == PunctuatorId::RightShift) {
            const IntKind t = l.ity;
            const bool bad_count =
                ity_unsigned(ti, r.ity)
                    ? static_cast<std::uint64_t>(r.int_val) >= ity_bits(ti, t)
                    : (r.int_val < 0 || r.int_val >= ity_bits(ti, t));
            if (bad_count) return {};
            const unsigned n = static_cast<unsigned>(r.int_val);
            const std::uint64_t lu = static_cast<std::uint64_t>(l.int_val);
            if (is_wide(ti, t))
                return expr.punct_id == PunctuatorId::LeftShift
                    ? wide_of(ti, ir::wide_shl(ir::Wide::from_i64(l.int_val), n), t)
                    : int_of(ti, l.int_val >> std::min(n, 63u), t);
            if (expr.punct_id == PunctuatorId::LeftShift) {
                return int_of(ti, static_cast<std::int64_t>(lu << n), t);
            }
            if (ity_unsigned(ti, t)) {
                return int_of(ti, static_cast<std::int64_t>(lu >> n), t);
            }
            return int_of(ti, l.int_val >> n, t);
        }
        // Every other operator: both operands converted to the common
        // type ([expr.arith.conv]); the operation is done modulo 2^N
        // (exact for an unsigned type; for a signed one a well-formed
        // constant expression never overflows).
        const IntKind t = common_type(ti, l.ity, r.ity);
        if (is_wide(ti, t)) return eval_wide_binary(ti, expr.punct_id, l, r, t);
        const std::int64_t li = normalise_to(ti, l.int_val, t);
        const std::int64_t ri = normalise_to(ti, r.int_val, t);
        const std::uint64_t lu = static_cast<std::uint64_t>(li);
        const std::uint64_t ru = static_cast<std::uint64_t>(ri);
        const bool uns = ity_unsigned(ti, t);
        auto wrap = [&](std::uint64_t v) {
            return int_of(ti, static_cast<std::int64_t>(v), t);
        };
        const int ord = uns ? (lu < ru ? -1 : (lu > ru ? 1 : 0))
                            : (li < ri ? -1 : (li > ri ? 1 : 0));
        const ir::Wide lw = ir::Wide::from_i64(li);
        const ir::Wide rw = ir::Wide::from_i64(ri);
        // The most negative value of `t`, divided by -1, overflows.
        const bool min_by_minus_one =
            !uns && ri == -1
            && ir::wide_wrap(ir::wide_neg(lw), ti.int_rep(t).width_bits, true)
                   == lw
            && li != 0;
        switch (expr.punct_id) {
            case PunctuatorId::Plus:
                if (uns) return wrap(lu + ru);
                return signed_exact(ti, ir::wide_add(lw, rw), t);
            case PunctuatorId::Minus:
                if (uns) return wrap(lu - ru);
                return signed_exact(ti, ir::wide_sub(lw, rw), t);
            case PunctuatorId::Star:
                if (uns) return wrap(lu * ru);
                return signed_exact(ti, ir::wide_mul(lw, rw), t);
            case PunctuatorId::Slash:
                if (ri == 0) return {};
                if (uns) return wrap(lu / ru);
                if (min_by_minus_one) return {};
                return int_of(ti, li / ri, t);
            case PunctuatorId::Percent:
                if (ri == 0) return {};
                if (uns) return wrap(lu % ru);
                if (min_by_minus_one) return {};   // [expr.mul]/4
                if (ri == -1) return int_of(ti, 0, t);
                return int_of(ti, li % ri, t);
            case PunctuatorId::Less:
                return {FoldedValue::Bool, 0, ord < 0};
            case PunctuatorId::LessEqual:
                return {FoldedValue::Bool, 0, ord <= 0};
            case PunctuatorId::Greater:
                return {FoldedValue::Bool, 0, ord > 0};
            case PunctuatorId::GreaterEqual:
                return {FoldedValue::Bool, 0, ord >= 0};
            case PunctuatorId::Equal:
                return {FoldedValue::Bool, 0, ord == 0};
            case PunctuatorId::NotEqual:
                return {FoldedValue::Bool, 0, ord != 0};
            case PunctuatorId::Amp:   return wrap(lu & ru);
            case PunctuatorId::Pipe:  return wrap(lu | ru);
            case PunctuatorId::Caret: return wrap(lu ^ ru);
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
            default:   // `true + true`
                return eval_binary(ti, expr, bool_as_int(l.bool_val), bool_as_int(r.bool_val));
        }
    }
    return {};
}

FoldedValue eval_unary(const target::TargetInfo& ti, const Node& expr, const FoldedValue& o) {
    if (o.kind == FoldedValue::Int) {
        // #1839 — in the operand's (promoted) type: `-1u` and `~0u` are
        // 4294967295, not -1.
        const std::uint64_t u = static_cast<std::uint64_t>(o.int_val);
        switch (expr.punct_id) {
            case PunctuatorId::Plus:
                return o;
            case PunctuatorId::Minus:
                // #2319 — `-INT_MIN` overflows a signed type.
                if (ti.is_signed(o.ity))
                    return signed_exact(
                        ti, ir::wide_neg(ir::Wide::from_i64(o.int_val)), o.ity);
                if (is_wide(ti, o.ity)) return wide_of(ti, ir::wide_neg(ir::Wide::from_i64(o.int_val)), o.ity);
                return int_of(ti, static_cast<std::int64_t>(0 - u), o.ity);
            case PunctuatorId::Tilde:
                return int_of(ti, static_cast<std::int64_t>(~u), o.ity);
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
            case PunctuatorId::Plus:
            case PunctuatorId::Minus:
            case PunctuatorId::Tilde:
                // #1852 — the operand of unary `+`, `-` and `~` undergoes
                // integral promotion ([expr.unary.op]/7, /8, /10): a `bool`
                // is the `int` 0 or 1 ([conv.prom]/6), so `-true` is -1.
                return eval_unary(ti, expr, bool_as_int(o.bool_val));
            default:
                return {};
        }
    }
    return {};
}

FoldedValue eval(const Node& expr, int depth, const EvalCtx& ctx);

// Use the same code-unit value as runtime lowering and registry keys.
FoldedValue eval_char_literal(const target::TargetInfo& ti, const Node& lit) {
    if (!lit.ud_suffix.empty()) return {};
    const auto value = ast_literals::character_value(lit, ti);
    if (!value) return {};
    // The literal's type ([lex.ccon]: its encoding prefix), promoted
    // ([conv.prom]/1-2 — the folder carries promoted types only).
    return int_of(ti, *value,
                  promoted_int_kind(character_literal_kind_of(lit), ti));
}

const Node* enumerator_init(const Node& e) {
    return (e.children.size() >= 2 && e.children[1]) ? e.children[1].get()
                                                      : nullptr;
}

// The enumerators of an EnumDecl, in source order (the slot layout
// read through the ONE reader, `ast_helpers::enum_decl_parts`).
std::vector<const Node*> enumerators_of(const Node& ed) {
    std::vector<const Node*> es;
    const ast_helpers::EnumDeclParts parts = ast_helpers::enum_decl_parts(ed);
    for (std::size_t k = parts.first_enumerator; k < ed.children.size();
         ++k) {
        const Node* c = ed.children[k].get();
        if (c && c->kind == NodeKind::Enumerator) es.push_back(c);
    }
    return es;
}

// Has the enumeration no fixed underlying type ([dcl.enum]/5)?
bool is_unfixed_enum(const Node& ed) {
    return !ast_helpers::enum_decl_parts(ed).base && !is_scoped_enum(ed);
}

// The fixed underlying type of an enumeration that has one: the enum-base, or
// `int` for a scoped enumeration. None where the base is no builtin type yet.
std::optional<IntKind> fixed_enum_kind(const Node& ed, const target::TargetInfo& ti) {
    if (is_unfixed_enum(ed)) return std::nullopt;
    NodePtr storage;
    const Node* base = through_pinned_aliases(enum_underlying_type(ed, storage, ti));
    return base ? int_kind_of(*base) : std::nullopt;
}

// What an enumerator's initializer asks the compilation; none outside one.
const EnumeratorInitializerScope* g_enumerator_initializers = nullptr;

// `ctx` evaluates an initializer of an enumeration.
void ask_the_compilation(EvalCtx& ctx) {
    if (!g_enumerator_initializers) return;
    ctx.sizeof_query = &g_enumerator_initializers->sizes;
    ctx.selected_definition = &g_enumerator_initializers->calls;
}

// The scope that the names in the enumeration `decl` are looked up from.
Scope* scope_of_enumeration(const Node& decl) {
    if (!g_enumerator_initializers) return nullptr;
    for (const auto& d : g_enumerator_initializers->st.all_decls())
        if (d && d->ast_node == &decl && d->kind == DeclKind::Type) return d->introduced_scope;
    return nullptr;
}

// The VALUES of the first `count` enumerators of one enumerator-list,
// in declaration order, through the ONE folder ([dcl.enum]/2): an
// enumerator WITH an initialiser has its folded value, one WITHOUT is
// its predecessor's value + 1 (0 for the first). A link that does not
// fold is `None`, and so is every implicit follower of it — never a
// guess (the pre-n1 scope-build fold kept a running counter through a
// non-literal initialiser, so `enum { A = 1 << 3, B }` read A == 0,
// B == 1). A predecessor of UINT64_MAX has no representable successor
// here: `None` too. The list is folded front to back ONCE, so a chain
// of initialisers naming their predecessors costs no recursion.
//
// n1-r3 — `prior` (optional) is an earlier fold of the SAME list: an
// entry that folded to an integer there is taken as is (a folded
// integer never changes afterwards — see `folded_enumerator_list`),
// so only the entries that did not fold are evaluated again.
std::vector<FoldedValue> fold_enumerator_list(const target::TargetInfo& ti, 
    const std::vector<const Node*>& es, std::size_t count, int depth,
    EnumLeg leg, bool unfixed, const std::vector<FoldedValue>* prior = nullptr,
    const Node* decl = nullptr) {
    std::vector<FoldedValue> vals;
    vals.reserve(count);
    const std::optional<IntKind> fixed = decl ? fixed_enum_kind(*decl, ti) : std::nullopt;
    for (std::size_t k = 0; k < count && k < es.size(); ++k) {
        FoldedValue v;
        if (prior && k < prior->size()
            && (*prior)[k].kind == FoldedValue::Int) {
            v = (*prior)[k];
        } else if (const Node* init = enumerator_init(*es[k])) {
            EvalCtx ctx(ti);
            ctx.leg = leg;
            ask_the_compilation(ctx);
            ctx.siblings = &es;
            ctx.sibling_vals = &vals;
            ctx.declared = k;
            ctx.enum_decl = decl;
            v = eval(*init, depth + 1, ctx);
            if (v.kind == FoldedValue::Bool) v = bool_as_int(v.bool_val);
        } else if (k == 0) {
            v = int_of(ti, 0, IntKind::Int);
        } else if (vals[k - 1].kind == FoldedValue::Int) {
            // #1839 — [dcl.enum]/5: the predecessor's type, unless the
            // incremented value does not fit it (then the first signed
            // kind of int, long, long long that holds it — by WIDTH); no
            // successor of a 64-bit maximum.
            const FoldedValue& p = vals[k - 1];
            const bool pu64 = is_u64_pattern(ti, p);
            if (pu64 ? p.int_val == -1
                     : p.int_val == std::numeric_limits<std::int64_t>::max()) {
                // 2^64 - 1 has no successor; INT64_MAX has one only in a
                // 64-bit unsigned kind (stored as its bit pattern).
                if (!pu64 && (unfixed || ity_unsigned(ti, p.ity))) {
                    const std::int64_t next = std::numeric_limits<std::int64_t>::min();
                    const std::optional<IntKind> wide =
                        unfixed_enum_underlying_kind(0, next, true, ti);
                    if (wide) v = int_of(ti, next, *wide);
                }
            } else {
                const std::int64_t next = static_cast<std::int64_t>(
                    static_cast<std::uint64_t>(p.int_val) + 1);
                if (int_kind_holds_value(p.ity, next, pu64, ti)) {
                    v = int_of(ti, next, p.ity);
                } else {
                    const IntKind wider[] = {IntKind::Int, IntKind::Long,
                                             IntKind::LongLong};
                    for (IntKind w : wider) {
                        if (int_kind_holds_value(w, next, pu64, ti)) {
                            v = int_of(ti, next, w);
                            break;
                        }
                    }
                }
            }
        }
        if (v.kind != FoldedValue::Int) v = {};
        // [dcl.enum]/5: a fixed type is the type of each enumerator, in the
        // list as well: `enum : unsigned { a = 1, b = a - 5 > 0 }`.
        else if (fixed)
            v = int_of(ti, convert_to_int_kind(v.int_val, *fixed, ti),
                       promoted_int_kind(*fixed, ti));
        vals.push_back(v);
    }
    return vals;
}

// n1-r2 (F1) — the folded list, memoised per EnumDecl. Without it
// every read outside a list fold refolded the list PREFIX, so a list
// whose initialisers read OTHER enums' lists (or were read enumerator
// by enumerator) paid O(n) per read, and — before the sibling-pin arm
// in `eval` — a QUALIFIED sibling (`A1 = E::A0 + 1`) restarted the
// prefix fold from inside the fold: T(k) = 2^k. The key is the
// EnumDecl node by identity (`NodeKey`: address + serial, so a
// recycled address never hits a stale entry) and the leg; an
// instance copy of an enum is a distinct node and gets its own entry.
// `in_progress` makes a re-entry into the SAME list (a cycle through a
// mis-pinned name — `enum E { A = F::X }; enum F { X = E::A };`)
// answer None instead of recursing; each list is entered at depth 0
// (a folded value never depends on the reader's depth).
//
// n1-r3 (F3) — what is kept, per ENTRY. An entry that folded to an
// integer is final: the tree it was read from can only gain values
// (substitution turns a dependent name into a value, a pin is added,
// never taken back), and a folded integer never changes afterwards.
// An entry that did NOT fold (`None`) is NOT final — it can be an
// unfinished tree (an instance copy read before its substitution /
// pinning), so a later read must evaluate it again; only the None
// entries are, the integers come from the memo. A None is kept for
// exactly ONE OUTERMOST list fold (`none_read`): every list a single
// read reaches is folded at most once in that read, however many
// times its initialisers name it (before this, a list with ONE
// enumerator that does not fold — `C = f()` — was refolded in full at
// every read, and each refold re-read the incomplete lists it names:
// a chain of 15 such lists with 3 qualified reads each took 56 s).
// Nothing mutates the tree inside one read — the fold is a pure
// function of it — so a None kept within the read can never hide a
// value that substitution produced; the next outermost read starts a
// fresh `none_read` and evaluates every None again.
struct EnumListMemo {
    std::vector<FoldedValue> vals;
    std::uint64_t none_read = 0;   // the outermost read that computed vals
    bool in_progress = false;
    bool complete = false;
};
// The folded values depend on the target (widths, promoted types), so
// the memo belongs to ONE target: asked for another, it starts over.
std::unordered_map<NodeKey, EnumListMemo, NodeKeyHash> g_enum_list_memo[2];
const target::TargetInfo* g_enum_list_memo_target = nullptr;
std::unordered_map<NodeKey, EnumListMemo, NodeKeyHash>&
enum_list_memo(const target::TargetInfo& ti, EnumLeg leg) {
    if (g_enum_list_memo_target != &ti) {
        g_enum_list_memo[0].clear();
        g_enum_list_memo[1].clear();
        g_enum_list_memo_target = &ti;
    }
    return g_enum_list_memo[leg == EnumLeg::Any ? 1 : 0];
}
// The outermost-read counter and the nesting of list folds under it
// (0 = no list fold running: the next one is an outermost read).
std::uint64_t g_enum_outer_read = 0;
int g_enum_list_nesting = 0;

// The folded values of every enumerator of `decl` (`es` = its
// enumerators), through the memo above; empty on a re-entry.
std::vector<FoldedValue> folded_enumerator_list(const target::TargetInfo& ti, 
    const Node& decl, const std::vector<const Node*>& es, EnumLeg leg) {
    auto& memo = enum_list_memo(ti, leg);
    const NodeKey key(&decl);
    std::vector<FoldedValue> prior;
    {
        auto it = memo.find(key);
        if (it != memo.end()) {
            const EnumListMemo& m = it->second;
            if (m.in_progress) return {};
            if (m.complete) return m.vals;
            if (g_enum_list_nesting > 0 && m.none_read == g_enum_outer_read
                && m.vals.size() == es.size()) {
                return m.vals;   // already folded in THIS read
            }
            prior = m.vals;
        }
    }
    if (g_enum_list_nesting == 0) ++g_enum_outer_read;
    const std::uint64_t read = g_enum_outer_read;
    memo[key].in_progress = true;
    struct Nest {
        Nest() { ++g_enum_list_nesting; }
        ~Nest() { --g_enum_list_nesting; }
    };
    std::vector<FoldedValue> vals;
    {
        Nest nest;
        vals = fold_enumerator_list(ti, es, es.size(), 0, leg, is_unfixed_enum(decl),
                                    prior.empty() ? nullptr : &prior, &decl);
    }
    bool complete = true;
    for (const FoldedValue& v : vals) {
        if (v.kind != FoldedValue::Int) { complete = false; break; }
    }
    EnumListMemo& m = memo[key];   // `memo` may have rehashed
    m.in_progress = false;
    m.complete = complete;
    m.none_read = read;
    m.vals = vals;
    return vals;
}

FoldedValue folded_enumerator_at(const target::TargetInfo& ti, const Node& decl,
                                 const std::vector<const Node*>& es,
                                 std::size_t idx, EnumLeg leg) {
    auto& memo = enum_list_memo(ti, leg);
    auto it = memo.find(NodeKey(&decl));
    if (it != memo.end() && !it->second.in_progress
        && idx < it->second.vals.size()
        && it->second.vals[idx].kind == FoldedValue::Int) {
        return it->second.vals[idx];   // an integer entry is final
    }
    const std::vector<FoldedValue> vals =
        folded_enumerator_list(ti, decl, es, leg);
    return idx < vals.size() ? vals[idx] : FoldedValue{};
}

// The value of enumerator `en` of EnumDecl `decl`, or None.
FoldedValue fold_enumerator_in(const target::TargetInfo& ti, const Node& decl, const Node& en, int depth,
                               EnumLeg leg) {
    const std::vector<const Node*> es = enumerators_of(decl);
    std::size_t idx = es.size();
    for (std::size_t i = 0; i < es.size(); ++i) {
        if (es[i] == &en) { idx = i; break; }
    }
    if (idx == es.size()) {
        // The pin reaches an enumerator of a DIFFERENT copy of the enum
        // (a primary's, a C-2 residue): only its own explicit
        // initialiser can answer, and guessing would fabricate a value.
        const Node* init = enumerator_init(en);
        if (!init) return {};
        EvalCtx ctx(ti);
        ctx.leg = leg;
        ask_the_compilation(ctx);
        const FoldedValue v = eval(*init, depth + 1, ctx);
        if (v.kind == FoldedValue::Int) return v;
        if (v.kind == FoldedValue::Bool) return bool_as_int(v.bool_val);
        return {};
    }
    return folded_enumerator_at(ti, decl, es, idx, leg);
}

// C-4 rule (b), review note N1. The value of an enumerator IN THIS
// INSTANCE, folded through the ONE folder. `Declaration` carries no
// value field (n1): a value filled at scope-build time is computed
// BEFORE any substitution, so for `enum : int { k = sizeof(T) * 2, m
// };` it read `m == 1` in EVERY instance — `Arr<m>` would be filed as
// the single plausible key `Arr<1>` (true values 9 and 3), a fabricated
// literal `materialize_one`'s refusal can never catch. When any link of
// the chain cannot fold, this returns nothing and the loud refusal
// fires instead.
FoldedValue fold_enumerator(const target::TargetInfo& ti, const Declaration& ed, int depth, EnumLeg leg) {
    const Node* en = ed.ast_node;
    const Node* decl = ed.enum_decl_node;
    if (!en || en->kind != NodeKind::Enumerator || !decl) return {};
    if (leg == EnumLeg::PerInstanceOnly) {
        // PER-INSTANCE enumerators only. A namespace-scope enum names
        // one value program-wide, so its name is already a stable key
        // component and folding it CHANGES an existing key spelling — a
        // whole-program hazard (#1040). Measured: folding
        // `subrange_kind::sized` re-spells `subrange<…,
        // subrange_kind::sized>` as `subrange<…, 1>`, which files a
        // second decoy beside the first and gains two Placeholders in
        // `subrange::next` / `::prev`. Only an enum declared inside a
        // template has a different value per instance, which is the
        // whole reason [temp.type]/1 needs the value here.
        const Scope* home = ed.owning_scope;
        if (!home || !scope_pred::is_class(home)) return {};
        if (!scope_inside_template(home)
            && !(home->owning_decl && home->owning_decl->is_specialization)) {
            return {};
        }
    }
    const FoldedValue v = fold_enumerator_in(ti, *decl, *en, depth, leg);
    if (v.kind != FoldedValue::Int) return v;
    // #1842 — after the closing brace an enumerator has the ENUM's type
    // ([dcl.enum]/5), which converts to its underlying type and
    // promotes to it ([conv.prom]/3-4): `enum { X = ~0u }` is an
    // `unsigned int` 4294967295, `enum : unsigned char { C = 255 }` an
    // `int` 255. An underlying type that is not (yet) a builtin — an
    // alias enum-base, a list that does not fold — keeps the
    // initialiser's own type.
    //
    // The underlying type needs the WHOLE list folded; a list the memo
    // already holds as incomplete (or is folding right now) has none,
    // and asking again would refold its None entries at every read —
    // the exponential chain the memo's `none_read` exists to stop.
    if (is_unfixed_enum(*decl)) {
        const auto& memo = enum_list_memo(ti, EnumLeg::Any);
        const auto it = memo.find(NodeKey(decl));
        if (it != memo.end()
            && (it->second.in_progress || !it->second.complete)) {
            return v;
        }
    }
    NodePtr storage;
    const Node* ut = enum_underlying_type(*decl, storage, ti);
    while (ut && ut->kind == NodeKind::QualifiedType && !ut->children.empty()) {
        ut = ut->children[0].get();
    }
    if (!ut || ut->kind != NodeKind::BuiltinType) return v;
    // The value is the underlying type's; its TYPE in an expression is
    // the enumeration's promotion — by the value RANGE for one with no
    // fixed type ([conv.prom]/3: `enum { a = 1 }` is stored in `unsigned
    // int` and promotes to `int`, #2314), the fixed type's promotion
    // otherwise (/4). A scoped enumeration does not promote; it keeps the
    // underlying type's reading, as before.
    NodePtr promo_storage;
    const Node* pt = enum_promotion_type(*decl, promo_storage, ti);
    while (pt && pt->kind == NodeKind::QualifiedType && !pt->children.empty()) {
        pt = pt->children[0].get();
    }
    if (!pt || pt->kind != NodeKind::BuiltinType) pt = ut;
    return int_of(ti, narrow_to_builtin(ti, v.int_val, *ut), promoted_ity(ti, *pt));
}

const Declaration* plain_class_of(const Node* type);   // below

// #3011 — the Declaration a constant's NAME denotes: its pin, or the pin
// of a qualified name's last component, or — for a qualified name whose
// trailing components are UNPINNED — the member the rest of the name
// names inside the class its last pinned component denotes (nested
// classes by name, then the one member of the leaf's name). A
// substitution leaves exactly that shape: `B::value` in
// `template<class B> struct S { static constexpr int v =
// cond<B::value>::v; };` becomes `G::value` for `S<G>`, the head pinned
// through the argument `G` and the member never looked up (it was
// dependent), so every read below answered "no value" and the
// variable-template fold's specialisation pick kept the PRIMARY `cond`
// for `cond<G::value>` ([temp.class.spec.match]/1-2 select by the
// argument's VALUE). Only classes that are not templates and are not
// nested in one: a member of a template's pattern is not the member of
// the specialisation the read means.
const Declaration* plain_class_member(const Declaration* cls,
                                      std::string_view name) {
    if (!cls || cls->kind != DeclKind::Type || cls->is_template
        || !cls->ast_node || cls->ast_node->kind != NodeKind::ClassDecl
        || !cls->introduced_scope
        || cls->introduced_scope->kind != ScopeKind::Class) {
        return nullptr;
    }
    // (An explicit specialization is written below an empty parameter list.)
    const auto in_pattern = [](const Scope* s) {
        for (; s; s = s->parent)
            if (s->kind == ScopeKind::TemplateParams && !s->by_name.empty()) return true;
        return false;
    };
    if (in_pattern(cls->owning_scope)) return nullptr;
    if (const auto* hit = cls->introduced_scope->find_direct(name); hit && !hit->empty())
        return hit->size() == 1 ? hit->front() : nullptr;
    // A member of a base, which may be an instance: `struct D : A<int*> {};`, `D::value`.
    std::vector<Declaration*> found;
    bool ambiguous = false, undecided = false;
    collect_class_base_members(cls, name, found, ambiguous, &undecided);
    return found.size() == 1 && !ambiguous && !undecided && !in_pattern(found.front()->owning_scope) ? found.front()
                                                                                                     : nullptr;
}
// #3143 r3 — and the ENUMERATOR a name reaches through an enumeration
// or through any alias of one: `E::c` with `using E = typename
// X::type;` in the instance `G<H>` (its `c` never looked up, `E`
// pinned to the instance's alias of `H::type`), `EA::c` with `using EA
// = E;`. The enumeration is the one `enumeration_type_decl_named`
// peels the alias to — the same chain the key's own speller follows —
// and, as above, not one declared in a template's pattern.
const Declaration* plain_enumerator_member(const Declaration* cur,
                                           std::string_view name) {
    if (!cur || cur->kind != DeclKind::Type || !cur->ast_node) {
        return nullptr;
    }
    const Declaration* e = nullptr;
    if (cur->ast_node->kind == NodeKind::EnumDecl) {
        e = cur;
    } else if (const Node* tgt = ast_helpers::alias_target_of(*cur->ast_node)) {
        e = enumeration_type_decl_named(*tgt);
    }
    if (!e || !e->introduced_scope || !enumeration_value_keyable(*e)) {
        return nullptr;
    }
    const auto* hit = e->introduced_scope->find_direct(name);
    if (!hit || hit->size() != 1 || !hit->front()
        || hit->front()->kind != DeclKind::Enumerator) {
        return nullptr;
    }
    return hit->front();
}
const Declaration* constant_name_decl(const Node& name) {
    const Declaration* d = name.resolved_decl;
    if (d || name.children.empty() || !name.children.back()) return d;
    const Node& leaf = *name.children.back();
    if (leaf.resolved_decl || name.kind != NodeKind::QualifiedName) {
        return leaf.resolved_decl;
    }
    // The last pinned component, every component after it a plain
    // unpinned, non-dependent name.
    std::size_t j = name.children.size() - 1;
    while (j > 0) {
        const Node* c = name.children[j].get();
        if (!c || c->kind != NodeKind::NameRef || c->is_dependent
            || c->resolved_decl) {
            return nullptr;
        }
        --j;
        const Node* prev = name.children[j].get();
        if (prev && prev->kind == NodeKind::TemplateId) break;   // `C<int>::p`
        // (`n::A::k` is written as one path, `R::k` with `n::A` for `R` as two.)
        if (prev && (prev->kind == NodeKind::NameRef || prev->kind == NodeKind::QualifiedName) && prev->resolved_decl
            && !prev->is_dependent) {
            break;
        }
    }
    const Node* head = name.children[j].get();
    const Declaration* cur = head && head->kind == NodeKind::TemplateId ? plain_class_of(head)
        : head && (head->kind == NodeKind::NameRef || head->kind == NodeKind::QualifiedName) ? head->resolved_decl : nullptr;
    if (j + 1 >= name.children.size() || !cur) return nullptr;
    // `type::k` with `using type = A<char>;`.
    if (head->kind != NodeKind::TemplateId && cur->ast_node && ast_helpers::alias_target_of(*cur->ast_node))
        if (const Declaration* const cls = plain_class_of(head)) cur = cls;
    for (std::size_t k = j + 1; cur && k < name.children.size(); ++k) {
        const Declaration* m = plain_class_member(cur, name.children[k]->text);
        cur = m ? m : plain_enumerator_member(cur, name.children[k]->text);
    }
    if (!cur
        || (cur->kind != DeclKind::Variable
            && cur->kind != DeclKind::Enumerator)) {
        return nullptr;
    }
    return cur;
}

// The Declaration behind a name that denotes an ENUMERATOR, or null.
// Mirrors `integral_object_type`'s two-step pin lookup: a NameRef
// carries the pin itself, a QualifiedName (`E::k`, `Box<int>::E::k`)
// carries it on its last component.
const Declaration* enumerator_decl(const Node& name) {
    const Declaration* d = constant_name_decl(name);
    if (!d || d->kind != DeclKind::Enumerator) return nullptr;
    return d;
}

// The declared type of the VarDecl a constant name is pinned to, peeled
// through `const` / `volatile` wrappers — or null when the declaration
// is not a plain builtin object. A REFERENCE or POINTER NTTP argument
// names the OBJECT, not its value, so only a BuiltinType shape may be
// replaced by a literal (#1186).
const Node* integral_object_type(const Node& name) {
    const Declaration* d = constant_name_decl(name);
    if (!d || d->kind != DeclKind::Variable) return nullptr;
    const Node* var = d->ast_node;
    if (!var || var->kind != NodeKind::VarDecl || var->children.empty()) {
        return nullptr;
    }
    const Node* t = var->children[0].get();
    while (t && t->kind == NodeKind::QualifiedType && !t->children.empty()) {
        t = t->children[0].get();
    }
    t = t ? nttp_param_builtin(*t) : nullptr;
    // An integer kind (the ONE mapping); float/double/void/auto are not
    // an NTTP value.
    return t && int_kind_of(*t) ? t : nullptr;
}

// Narrow `v` to the width and signedness of a builtin integral type, so
// `static constexpr unsigned char k = 300;` folds to 44 and not to 300 —
// the ONE conversion (`convert_to_int_kind`), which the key speller's
// cast leg asks too, so this fold's literal and that key agree.
std::int64_t narrow_to_builtin(const target::TargetInfo& ti, std::int64_t v, const Node& t) {
    const std::optional<IntKind> k = int_kind_of(t);
    if (!k) return v;
    return convert_to_int_kind(v, *k, ti);
}

// #1839 — the type a value of builtin integral type `t` has after the
// integral promotions ([conv.prom], `promoted_int_kind`). A node that
// names no integer kind reads `int` (the callers ask only after checking
// the type is integral).
IntKind promoted_ity(const target::TargetInfo& ti, const Node& t) {
    const std::optional<IntKind> k = int_kind_of(t);
    if (!k) return IntKind::Int;
    return promoted_int_kind(*k, ti);
}

// The conversion of an arithmetic constant or a pointer to the builtin type
// `t` ([conv.integral], [conv.bool], [conv.double], [conv.fpint]) — what a C-style, `static_cast`
// or functional cast yields; `t` peeled through cv wrappers. No value
// for void / auto or an operand of another type.
FoldedValue cast_to_builtin(const target::TargetInfo& ti, const Node* t, const FoldedValue& v) {
    t = t ? nttp_param_builtin(*t) : nullptr;
    if (!t) return {};
    if (t->keyword_id == KeywordId::Bool) return as_bool(v);
    if (v.kind != FoldedValue::Int && v.kind != FoldedValue::Bool && v.kind != FoldedValue::Real) return {};
    const std::optional<IntKind> to = int_kind_of(*t);
    if (!to) return real_converted(v, *t, ti);
    if (v.kind == FoldedValue::Real) return real_as_integral(v, *t, ti);
    if (is_wide(ti, *to) && v.kind == FoldedValue::Int) return converted_to(ti, v, *to);
    return int_of(ti, narrow_to_builtin(ti, v.kind == FoldedValue::Int ? v.int_val : v.bool_val ? 1 : 0, *t),
                  promoted_ity(ti, *t));
}

// #2058 — the EnumDecl a cast's target type names (cv peeled; a name
// pinned to the enumeration, or a qualified name whose last component
// is); null for anything else.
const Node* enum_decl_of_type(const Node* t) {
    // #3143 — through PINNED alias hops too (`using EA = E;` makes
    // `EA(1)` the cast to `E`); bounded, as a cyclic alias is malformed.
    for (int hops = 0; t && hops < 16; ++hops) {
        while (t && t->kind == NodeKind::QualifiedType
               && !t->children.empty()) {
            t = t->children[0].get();
        }
        if (!t) return nullptr;
        const Declaration* d = t->resolved_decl;
        if (!d && t->kind == NodeKind::QualifiedName && !t->children.empty()
            && t->children.back()) {
            d = t->children.back()->resolved_decl;
        }
        if (d && d->ast_node && d->ast_node->kind == NodeKind::EnumDecl) {
            return d->ast_node;
        }
        if (!d || d->kind != DeclKind::Type || !d->ast_node) return nullptr;
        t = ast_helpers::alias_target_of(*d->ast_node);
    }
    return nullptr;
}

// Calls and constant initializers inside of one another: `sum(200)` needs as many. The hosts go to 512;
// one level takes some 6 KB of the stack.
constexpr int kMaxNameFoldDepth = 256;
constexpr int kMaxFoldedCalls = 1 << 18;
long g_constant_evaluations_cut = 0;   // `constant_evaluations_cut`

bool too_deep(int depth) {
    if (depth < kMaxNameFoldDepth) return false;
    ++g_constant_evaluations_cut;
    return true;
}

bool volatile_object_type(const Node* type);

// The string literal that initializes an array with elements of the type `elem`, `"abc"` or `{"abc"}`; or null.
const Node* string_for_array(const Node& elem, const Node& init, const target::TargetInfo& ti) {
    const Node* const text = init.kind == NodeKind::InitList && init.children.size() == 1 && init.children[0]
        ? init.children[0].get() : &init;
    const std::optional<IntKind> k = text->kind == NodeKind::StringLit && text->ud_suffix.empty() ? int_kind_of(elem)
                                                                                                 : std::nullopt;
    if (!k) return nullptr;
    const IntKind unit = ast_literals::encoding_kind(*text);
    const bool narrow = *k == IntKind::Char || *k == IntKind::SChar || *k == IntKind::UChar;
    const std::size_t size = ti.int_rep(unit).size;
    return (*k == unit || (narrow && (unit == IntKind::Char || unit == IntKind::Char8)))
            && size && text->text.size() % size == 0 ? text : nullptr;
}

bool is_string_for(const Node& type, const Node& init, const target::TargetInfo& ti) {
    return type.kind == NodeKind::ArrayType && !type.children.empty() && type.children[0]
        && string_for_array(*type.children[0], init, ti);
}

// The constexpr keyword alone is not a validity certificate. Before
// projecting a member, prove every initializer clause constant and every
// integral list conversion representable (including unselected siblings).
bool constant_aggregate_initializer(const Node& declared_type, const Node& initializer,
                                    int depth, const EvalCtx& ctx) {
    if (too_deep(depth) || volatile_object_type(&declared_type)) return false;
    const Node* type = &declared_type;
    for (int hop = 0; type && hop < kMaxNameFoldDepth; ++hop) {
        type = ast_helpers::peel_cv(type);
        const Node* next = value_category::alias_hop_through_pin(type);
        if (!next) break;
        type = next;
    }
    if (!type) return false;
    // #3106 — an ARRAY of constants, with explicit positional braces:
    // every clause constant, at most `bound` of them, and an element of
    // compound type braced on its own (brace elision would move every
    // later clause's index, so it is refused, never guessed).
    if (type->kind == NodeKind::ArrayType) {
        if (type->children.empty() || !type->children[0]) return false;
        const Node& elem = *type->children[0];
        if (string_for_array(elem, initializer, *ctx.ti)) return true;
        if (initializer.kind != NodeKind::InitList) return false;
        if (type->children.size() >= 2 && type->children[1]) {
            EvalCtx fresh(*ctx.ti);
            fresh.leg = ctx.leg;
            const FoldedValue bound = eval(*type->children[1], depth + 1, fresh);
            if (bound.kind != FoldedValue::Int || bound.int_val < 0
                || static_cast<std::uint64_t>(bound.int_val)
                       < initializer.children.size()) return false;
        }
        const bool scalar = nttp_param_builtin(elem) != nullptr;
        for (const auto& clause : initializer.children) {
            if (!clause || clause->kind == NodeKind::DesignatedInit
                || (!scalar && clause->kind != NodeKind::InitList && !is_string_for(elem, *clause, *ctx.ti))
                || !constant_aggregate_initializer(elem, *clause, depth + 1, ctx))
                return false;
        }
        return true;
    }
    if (const auto kind = int_kind_of(*type)) {
        const Node* init = &initializer;
        while (init->kind == NodeKind::InitList && init->children.size() == 1
               && init->children[0]) init = init->children[0].get();
        EvalCtx fresh(*ctx.ti);
        fresh.leg = ctx.leg;
        const FoldedValue v = eval(*init, depth + 1, fresh);
        if (v.kind == FoldedValue::Bool)
            return int_kind_holds_value(*kind, v.bool_val ? 1 : 0, false, *ctx.ti);
        return v.kind == FoldedValue::Int
            && int_kind_holds_value(*kind, v.int_val,
                !int_is_signed(v.ity, *ctx.ti), *ctx.ti);
    }
    const Declaration* const cls = plain_class_of(type);
    const Node* body = class_body_of(cls);
    if (!body || body->keyword_id == KeywordId::Union || !cls->bases.empty()
        || !is_aggregate_class(cls) || initializer.kind != NodeKind::InitList) return false;
    const auto fields = own_data_members(cls);
    if (fields.size() != initializer.children.size()) return false;
    for (std::size_t i = 0; i < fields.size(); ++i) {
        const Node* field = fields[i]->ast_node;
        const Node* init = initializer.children[i].get();
        if (!field || field->kind == NodeKind::BitFieldDecl || field->children.empty()
            || !field->children[0] || !init || init->kind == NodeKind::DesignatedInit
            || !constant_aggregate_initializer(*field->children[0], *init, depth + 1, ctx))
            return false;
    }
    return true;
}

ConstantSubobject member_subobject(const ConstantSubobject& object, std::string_view name, const EvalCtx& ctx);
ConstantSubobject object_of(const Node& type, const Node& init, int depth, const EvalCtx& ctx);
ConstantSubobject aggregate_object(const Node& type, const Node& init, int depth, const EvalCtx& ctx);
ConstantSubobject array_object(const Node& type, const Node& init, int depth, const EvalCtx& ctx);
FoldedValue initialized(const Node& type, const Node& init, int depth, const EvalCtx& ctx);
bool taken_as_it_is(const Node& e, const FoldedValue& v);
NodePtr designator_of(const Node& e, int depth, const EvalCtx& ctx);
Scope* written_in(const EvalCtx& ctx);
FoldedValue read_constant(const Node& type, const Node& init, int depth, const EvalCtx& ctx, Scope* written_in = nullptr);
ConstantSubobject constant_subobject(const Node& expr, int depth, const EvalCtx& ctx);
ConstantSubobject constructed_object(const Node& type, const std::vector<const Node*>& args,
                                     int depth, const EvalCtx& ctx);
std::vector<const Node*> initializer_arguments(const Node& init);
const Declaration* constant_name_decl(const Node& name);
NodePtr make_int_lit(const target::TargetInfo& ti, std::int64_t v, const Node& src,
                     IntKind ity);
NodePtr make_bool_lit(bool v, const Node& src);

// `std::array<int, 3>`: the template-id, whose head is bound.
const Node* template_id_of_path(const Node* type) {
    const Node* const last = type && type->kind == NodeKind::QualifiedName && !type->children.empty() ? type->children.back().get() : nullptr;
    return last && last->kind == NodeKind::TemplateId && !last->children.empty() && last->children[0] && last->children[0]->resolved_decl
        ? last : type;
}

// The class a type names, through cv and pinned aliases; for a template-id
// the instance (its pin is the primary, not the class the arguments select).
// Null while there is none, and for anything still dependent.
const Declaration* plain_class_of(const Node* type) {
    for (int hop = 0; type && hop < kMaxNameFoldDepth; ++hop) {
        type = ast_helpers::peel_cv(type);
        const Node* next = value_category::alias_hop_through_pin(type);
        if (!next) break;
        type = next;
    }
    type = template_id_of_path(type);
    if (type && type->kind == NodeKind::TemplateId && type->children.size() > 1 && type->children[0]
        && !tree_has_dependent_name_ref(*type)) {
        const Declaration* const primary = class_template_primary(*type->children[0]);
        const Declaration* const cls = primary ? class_template_instance_decl(*type, primary) : nullptr;
        return cls && !cls->is_template && !cls->is_dependent ? cls : nullptr;
    }
    if (!type || type->is_dependent
        || (type->kind != NodeKind::NameRef && type->kind != NodeKind::QualifiedName))
        return nullptr;
    const Declaration* cls = type->resolved_decl;
    if (!cls && type->kind == NodeKind::QualifiedName && !type->children.empty()
        && type->children.back()) {
        if (type->children.back()->kind != NodeKind::NameRef) return nullptr;
        cls = type->children.back()->resolved_decl;
    }
    return cls && cls->kind == DeclKind::Type && !cls->is_template ? cls : nullptr;
}

// The declarations of a frame, or the members of an object in the making, with the value of each where it is known.
using ConstexprFrame = std::vector<std::pair<const Node*, FoldedValue>>;

// The type that `type` names, without cv and through aliases.
const Node* type_named(const Node* type) {
    for (int hop = 0; type && hop < kMaxNameFoldDepth; ++hop) {
        type = ast_helpers::peel_cv(type);
        const Node* const next = value_category::alias_hop_through_pin(type);
        if (!next) break;
        type = next;
    }
    return type;
}

bool is_array(const ConstantSubobject& o) {
    const Node* const t = o.init ? type_named(o.type) : nullptr;
    return t && t->kind == NodeKind::ArrayType;
}

// An array as the pointer to its first element ([conv.array]), which only one with a name has; all else as it is.
FoldedValue decayed(const FoldedValue& v) {
    if (v.kind != FoldedValue::Object || !is_array(v.held->object)) return v;
    return v.held->designated ? address_of(v.held->designated, v.held->object, 0) : FoldedValue{};
}

// The name of the class `cls`, bound to it.
Node name_of_class(const Declaration& cls, const Node& at) {
    Node n;
    n.kind = NodeKind::NameRef;
    n.text = cls.name;
    n.start_loc = at.start_loc;
    n.end_loc = at.end_loc;
    n.resolved_decl = const_cast<Declaration*>(&cls);
    return n;
}

// `static_cast<const C&>(x)`, where `cls` names C.
NodePtr cast_to_constant(const Node& cls, const Node& x) {
    const auto made = [&](NodeKind kind, NodePtr child) {
        auto n = std::make_unique<Node>();
        n->kind = kind;
        n->start_loc = x.start_loc;
        n->end_loc = x.end_loc;
        n->tu_order = x.tu_order;
        n->children.push_back(std::move(child));
        return n;
    };
    NodePtr type = made(NodeKind::ReferenceType, made(NodeKind::QualifiedType, deep_copy(cls)));
    type->punct_id = PunctuatorId::Amp;
    type->children[0]->keyword_id = KeywordId::Const;
    NodePtr cast = made(NodeKind::NamedCast, std::move(type));
    cast->keyword_id = KeywordId::StaticCast;
    cast->children.push_back(deep_copy(x));
    return cast;
}

const Declaration* class_with_member(const Declaration& member) {
    const Scope* in = member.owning_scope;
    while (in && in->kind == ScopeKind::TemplateParams) in = in->parent;
    return in && in->kind == ScopeKind::Class ? in->owning_decl : nullptr;
}

bool has_virtual_base(const Declaration& cls) {
    const auto facts = base_specifier_facts(&cls);
    return facts.size() != cls.bases.size()
        || std::any_of(facts.begin(), facts.end(), [](const BaseSpecifierFacts& f) { return f.is_virtual; })
        || std::any_of(cls.bases.begin(), cls.bases.end(), [](const Declaration* b) { return !b || has_virtual_base(*b); });
}

// The subobject of the class `base` in `o`, `o` itself for its own class. None where there is none or are several.
ConstantSubobject base_subobject(const ConstantSubobject& o, const Declaration* base, int hop = 0) {
    const Declaration* const cls = plain_class_of(o.type);
    if (!cls || !o.init || !base || hop > 64) return {};
    if (cls == base) return o;
    if (!o.built || o.init->kind != NodeKind::InitList || o.init->children.size() < cls->bases.size()) return {};
    ConstantSubobject found;
    for (std::size_t i = 0; i < cls->bases.size(); ++i) {
        if (!cls->bases[i] || !o.init->children[i]) continue;
        const auto type = std::make_shared<const Node>(name_of_class(*cls->bases[i], *o.type));
        ConstantSubobject part = base_subobject({type.get(), o.init->children[i].get(), o.built, type}, base, hop + 1);
        if (part.init && found.init) return {};
        if (part.init) found = std::move(part);
    }
    if (found.init) found.complete = o.complete ? o.complete : std::make_shared<const ConstantSubobject>(o);
    return found;
}

// A copy of the object `o`, which is a part of nothing.
ConstantSubobject copy_of(ConstantSubobject o) {
    o.complete = nullptr;
    return o;
}

// `v` as an object of the type `type`, or a reference to one, holds it: converted to a scalar type, or the object of a
// class or an array. Without a value where that is not known.
FoldedValue held_as(const Node& type, const FoldedValue& v, const target::TargetInfo& ti) {
    const Node* t = type_named(&type);
    if (t && t->kind == NodeKind::ReferenceType) t = t->children.empty() ? nullptr : type_named(t->children[0].get());
    if (!t || v.kind == FoldedValue::None) return {};
    if (ast_helpers::is_auto_builtin(*t)) return v.kind == FoldedValue::Real ? real_rounded(v, ti) : v;
    if (t->kind == NodeKind::BuiltinType) return cast_to_builtin(ti, t, v);
    if (t->kind == NodeKind::ArrayType) return v.kind == FoldedValue::Object && is_array(v.held->object) ? v : FoldedValue{};
    if (t->kind == NodeKind::PointerType) {
        if (v.kind == FoldedValue::Int && v.int_val == 0) return address_of(nullptr);
        const FoldedValue p = decayed(v);
        if (p.kind != FoldedValue::Address) return {};
        // A pointer to a base is not followed.
        const Declaration* const to = t->children.empty() ? nullptr : plain_class_of(t->children[0].get());
        const ConstantSubobject& o = p.held->object;
        return to && p.held->index < 0 && o.type && plain_class_of(o.type) != to ? address_of(p.held->designated) : p;
    }
    // #1840 — held as the enumeration's value: an unscoped one in the type it promotes
    // to ([conv.prom]/3-4, as the folder carries every value
    // promoted), a scoped one in its underlying type (it never
    // promotes; only casts and comparisons read it).
    if (const Node* const ed = enum_decl_of_type(t)) {
        NodePtr storage;
        const Node* as = enum_promotion_type(*ed, storage, ti);
        if (!as) as = enum_underlying_type(*ed, storage, ti);
        return as ? cast_to_builtin(ti, as, v) : FoldedValue{};
    }
    if (v.kind == FoldedValue::Ordering) return plain_class_of(t) ? v : FoldedValue{};
    const Declaration* const cls = v.kind == FoldedValue::Object ? plain_class_of(t) : nullptr;
    if (!cls || plain_class_of(v.held->object.type) == cls) return cls ? v : FoldedValue{};
    return object_value(base_subobject(v.held->object, cls));
}

// `array[index]`
NodePtr subscript_of(const Node& array, std::int64_t index, const target::TargetInfo& ti) {
    auto n = std::make_unique<Node>();
    n->kind = NodeKind::SubscriptExpr;
    n->start_loc = array.start_loc;
    n->end_loc = array.end_loc;
    n->children.push_back(deep_copy(array));
    n->children.push_back(make_int_lit(ti, index, array, ti.ptrdiff_type));
    return n;
}

// `v` as an item of a built list; null without a value.
NodePtr literal_of(const FoldedValue& v, const Node& src, const target::TargetInfo& ti) {
    switch (v.kind) {
        case FoldedValue::Int:  return make_int_lit(ti, v.int_val, src, v.ity);
        case FoldedValue::Bool: return make_bool_lit(v.bool_val, src);
        case FoldedValue::Real: return real_literal(v, src, ti);
        case FoldedValue::Address: {
            if (!v.held->designated && !is_null_address(v)) return nullptr;
            auto n = std::make_unique<Node>();
            n->kind = NodeKind::NullPtrLit;
            n->start_loc = src.start_loc;
            n->end_loc = src.end_loc;
            if (const Node* const at = v.held->designated.get()) {
                n->kind = NodeKind::UnaryOp;
                n->punct_id = PunctuatorId::Amp;
                n->children.push_back(v.held->index < 0 ? deep_copy(*at) : subscript_of(*at, v.held->index, ti));
            }
            return n;
        }
        case FoldedValue::Object: return deep_copy(*v.held->object.init);
        default: return nullptr;
    }
}

bool is_scalar_type(const Node& type) {
    const Node* const t = type_named(&type);
    return t && (t->kind == NodeKind::PointerType || nttp_param_builtin(*t) || enumeration_type_decl_named(*t));
}

// `type` without the aliases, whose declarations can be those of a copy of a function.
NodePtr type_without_aliases(const Node& type) {
    const Node* const t = type_named(&type);
    if (!t) return deep_copy(type);
    if (const Declaration* const cls = plain_class_of(t)) return std::make_unique<Node>(name_of_class(*cls, *t));
    NodePtr own = deep_copy(*t);
    if ((t->kind == NodeKind::ArrayType || t->kind == NodeKind::PointerType) && !t->children.empty() && t->children[0])
        own->children[0] = type_without_aliases(*t->children[0]);
    return own;
}

// `v` with a type of its own, where the type is written in a tree that `v` outlives.
FoldedValue lasting(FoldedValue v) {
    if ((v.kind != FoldedValue::Object && v.kind != FoldedValue::Address) || !v.held->object.type || v.held->object.made_type) return v;
    HeldValue own = *v.held;
    own.object.made_type = type_without_aliases(*own.object.type);
    own.object.type = own.object.made_type.get();
    v.held = std::make_shared<const HeldValue>(std::move(own));
    return v;
}

// What an object of the type `type`, or a reference to one, holds after the initialization with `init`.
FoldedValue initialized(const Node& type, const Node& init, int depth, const EvalCtx& ctx) {
    const Node* const named = type_named(&type);
    const bool reference = named && named->kind == NodeKind::ReferenceType && !named->children.empty();
    const Node& of = reference && named->children[0] ? *named->children[0] : type;
    const Node* const bare = type_named(&of);
    if (!bare || too_deep(depth)) return {};
    // `type_identity_t<S>`, `typename V<char>::value_type`
    if (ctx.symbols && (bare->kind == NodeKind::TemplateId || bare->kind == NodeKind::QualifiedName) && !is_scalar_type(of)
        && !plain_class_of(bare) && !tree_has_dependent_name_ref(type)) {
        NodePtr read = deep_copy(type);
        const AliasReading reading = read_aliases(read, *ctx.symbols);
        if (reading == AliasReading::Waits) note_class_request_waited_for();
        const Node* const now = reading == AliasReading::Read ? type_named(read.get()) : nullptr;
        if (now && (is_scalar_type(*now) || now->kind == NodeKind::ReferenceType || now->kind == NodeKind::ArrayType || plain_class_of(now)))
            return lasting(initialized(*read, init, depth + 1, ctx));
    }
    if (ast_helpers::is_auto_builtin(*bare) || ast_helpers::is_decltype_auto(*bare)) {
        const FoldedValue v = init.kind == NodeKind::InitList ? FoldedValue{} : eval(init, depth, ctx);
        if (reference || v.kind != FoldedValue::Object) return v;
        if (!taken_as_it_is(init, v)) return {};
        return is_array(v.held->object) ? decayed(v) : object_value(copy_of(v.held->object));
    }
    if (is_scalar_type(of)) {
        const Node* value = &init;
        while (value->kind == NodeKind::InitList && value->children.size() == 1 && value->children[0])
            value = value->children[0].get();
        if (value->kind == NodeKind::InitList && !value->children.empty()) return {};
        return held_as(of, value->kind == NodeKind::InitList ? int_of(*ctx.ti, 0, IntKind::Int) : eval(*value, depth, ctx), *ctx.ti);
    }
    if (!reference || init.kind == NodeKind::InitList) return object_value(object_of(of, init, depth + 1, ctx));
    const FoldedValue given = eval(init, depth, ctx);
    const FoldedValue bound = held_as(of, given, *ctx.ti);
    if (bound.kind != FoldedValue::None) return bound;
    EvalCtx again = ctx;
    const EvalCtx::Known known{&init, &given, ctx.known};
    again.known = &known;
    return object_value(object_of(of, init, depth + 1, again));
}

// What a member of the type `type` holds after the initialization with `src`, as an item of a
// built list; null when that is not known here. `held` is its value for the later members.
NodePtr held_by_member(const Node& type, const Node& src, int depth, const EvalCtx& ctx, FoldedValue& held) {
    held = initialized(type, src, depth + 1, ctx);
    return literal_of(held, src, *ctx.ti);
}

// Is the expression `e` a constant or a prvalue `C(…)`, `C{…}` of the class `cls`?
bool is_object_of(const Node& e, const Declaration* cls) {
    const Node* o = &e;
    while (o->kind == NodeKind::ParenExpr && o->children.size() == 1 && o->children[0]) o = o->children[0].get();
    if (!cls) return false;
    if (o->kind == NodeKind::CallExpr)
        return o->children.size() == 2 && o->children[1] && plain_class_of(o->children[0].get()) == cls;
    // The copy of an object, member by member: no constructor of the class can do otherwise.
    if (o->kind != NodeKind::NameRef && o->kind != NodeKind::QualifiedName) return false;
    const Declaration* d = constant_name_decl(*o);
    return d && d->kind == DeclKind::Variable && d->is_constexpr && d->ast_node && is_aggregate_class(cls)
        && d->ast_node->kind == NodeKind::VarDecl && !d->ast_node->children.empty()
        && plain_class_of(d->ast_node->children[0].get()) == cls;
}

// Does a constructor that the program wrote make a copy of an object of `cls`, or of a member or a base of it?
bool copies_by_constructor(const Declaration* cls, int hop = 0) {
    const Node* const body = class_body_of(cls);
    if (!body || hop > 64) return true;
    for (const auto& m : body->children) {
        const Node* member = m ? peel_member(m.get()) : nullptr;
        // (A template with a condition is taken to exclude its own class.)
        const bool is_template = member && member->kind == NodeKind::TemplateDecl && template_wraps_ctor(*member);
        if (is_template) {
            const Node* const written = member;
            member = nullptr;
            const auto find = [&](auto& self, const Node& n) -> void {
                if (is_ctor_node(n)) member = &n;
                else for (const auto& c : n.children) if (c) self(self, *c);
            };
            find(find, *written);
            if (std::any_of(written->children.begin(), written->children.end(), [](const NodePtr& c) {
                    return c && c->kind == NodeKind::RequiresClause; })) continue;
        }
        if (!member || !is_ctor_node(*member) || member->is_defaulted) continue;
        const Node* params = nullptr;
        for (const auto& c : member->children) if (c && c->kind == NodeKind::ParamList) params = c.get();
        const Node* const first = params && !params->children.empty() && params->children[0] ? ast_helpers::child_at(*params->children[0], 0) : nullptr;
        const Node* const type = first ? type_named(first) : nullptr;
        if (!type || type->kind != NodeKind::ReferenceType || (is_template && params->children.size() > 1)) continue;
        const Node* const to = type_named(type->children[0].get());
        if (is_template ? to && to->kind == NodeKind::NameRef : plain_class_of(to) == cls || (to && to->text == cls->name)) return true;
    }
    if (std::any_of(cls->bases.begin(), cls->bases.end(), [&](const Declaration* b) { return copies_by_constructor(b, hop + 1); })) return true;
    const auto fields = own_data_members(cls);
    return std::any_of(fields.begin(), fields.end(), [&](const Declaration* f) {
        const Node* t = f->ast_node && !f->ast_node->children.empty() ? type_named(f->ast_node->children[0].get()) : nullptr;
        while (t && t->kind == NodeKind::ArrayType && !t->children.empty()) t = type_named(t->children[0].get());
        const Declaration* const of = t ? plain_class_of(t) : nullptr;
        return of && copies_by_constructor(of, hop + 1); });
}

// May the object `e` with the value `v` be taken over as it is? A prvalue is no copy ([dcl.init.general]/16.6.1).
bool taken_as_it_is(const Node& e, const FoldedValue& v) {
    if (v.kind != FoldedValue::Object || is_array(v.held->object)) return true;
    const Declaration* const cls = plain_class_of(v.held->object.type);
    const Node* const o = ast_helpers::peel_parens(&e);
    return (o->kind == NodeKind::CallExpr && !o->children.empty() && cls && plain_class_of(o->children[0].get()) == cls)
        || !copies_by_constructor(cls);
}

enum class StmtResult { Next, Returned, Unknown, Break, Continue };
StmtResult exec_constexpr_stmt(const Node& s, ConstexprFrame& frame, int depth,
                               const EvalCtx& ctx, FoldedValue& ret, int& budget,
                               const Node* bare_effect = nullptr);
ConstantSubobject default_initialized(const Node& type, int depth, const EvalCtx& ctx);

// Is `type` a class that has no instance yet? It is asked for, and the value is known when it is made.
bool waits_for_class(const Node& type, const EvalCtx& ctx) {
    const Node* const named = ctx.symbols ? template_id_of_path(type_named(&type)) : nullptr;
    if (!named || named->kind != NodeKind::TemplateId || plain_class_of(named) || tree_has_dependent_name_ref(*named)
        || !request_class_instance(*named, *ctx.symbols)) return false;
    note_class_request_waited_for();
    return true;
}

// The object of the class or array type `type` that the initializer `init` makes.
ConstantSubobject object_of(const Node& type, const Node& init, int depth, const EvalCtx& ctx) {
    if (too_deep(depth)) return {};
    // (Where a name can mean something else than here, the list is built.)
    const Node* const named = type_named(&type);
    if (((!ctx.params && !ctx.self) || (named && is_string_for(*named, init, *ctx.ti)))
        && constant_aggregate_initializer(type, init, depth + 1, ctx)) return {&type, &init};
    if (volatile_object_type(&type)) return {};
    const bool array = named && named->kind == NodeKind::ArrayType;
    const Declaration* cls = plain_class_of(&type);
    if (!cls && !array) return waits_for_class(type, ctx), ConstantSubobject{};
    const auto args = initializer_arguments(init);
    if (args.size() == 1 && args[0] && args[0]->kind != NodeKind::InitList && args[0]->kind != NodeKind::DesignatedInit
        && (array || is_object_of(*args[0], cls) || init.kind != NodeKind::InitList
            || (ctx.params && args[0]->kind == NodeKind::NameRef))) {
        const FoldedValue given = eval(*args[0], depth + 1, ctx);
        if (given.kind == FoldedValue::Object) {
            const ConstantSubobject& same = given.held->object;
            if (array && is_array(same) && (init.kind != NodeKind::InitList || same.init->kind == NodeKind::StringLit)) return same;
            if (cls && plain_class_of(same.type) == cls && taken_as_it_is(*args[0], given)) return copy_of(same);
        }
        if (array && init.kind != NodeKind::InitList) return {};
        if (!array) {
            // Without a value it can be an object of the class: the parameter of the copy constructor is made of it again.
            static thread_local std::vector<std::pair<const Declaration*, const Node*>> made_of;
            const std::pair<const Declaration*, const Node*> this_one{cls, args[0]};
            if (given.kind == FoldedValue::None && std::find(made_of.begin(), made_of.end(), this_one) != made_of.end()) return {};
            made_of.push_back(this_one);
            const EvalCtx::Known known{args[0], &given, ctx.known};
            EvalCtx again = ctx;
            again.known = &known;
            const ConstantSubobject made = is_aggregate_class(cls) ? aggregate_object(type, init, depth + 1, again)
                                                                   : constructed_object(type, args, depth + 1, again);
            made_of.pop_back();
            return made;
        }
    }
    if (array) return array_object(type, init, depth + 1, ctx);
    return is_aggregate_class(cls) ? aggregate_object(type, init, depth + 1, ctx)
                                   : constructed_object(type, args, depth + 1, ctx);
}

// [dcl.init.aggr]/13 — the clause for an element of the type `type`, from `given[at]` on: that clause, or, for an array or an
// aggregate without braces of its own, a list in `made` of those that its elements take. Null where that is not certain.
const Node* clause_for_element(const Node& type, const std::vector<const Node*>& given, std::size_t& at, std::vector<NodePtr>& made,
                               int depth, const EvalCtx& ctx) {
    const Node* const first = given[at];
    const Node* const named = type_named(&type);
    const Declaration* const cls = plain_class_of(&type);
    if (!first || !named || first->kind == NodeKind::DesignatedInit) return nullptr;
    if (first->kind == NodeKind::InitList || is_scalar_type(type) || is_string_for(*named, *first, *ctx.ti)
        || (cls && (!is_aggregate_class(cls) || is_object_of(*first, cls)))) return given[at++];
    const FoldedValue v = eval(*first, depth + 1, ctx);   // only of a scalar is it certain that it is no object of `type`
    if (v.kind == FoldedValue::None) return nullptr;
    if (v.kind == FoldedValue::Object) {
        if (cls && plain_class_of(v.held->object.type) == cls) return given[at++];
        return nullptr;
    }
    std::vector<const Node*> types;
    if (cls) {
        if (!cls->bases.empty()) return nullptr;
        for (const Declaration* f : own_data_members(cls)) {
            if (!f->ast_node || f->ast_node->children.empty() || !f->ast_node->children[0]) return nullptr;
            types.push_back(f->ast_node->children[0].get());
        }
    } else {
        if (named->kind != NodeKind::ArrayType || named->children.size() != 2 || !named->children[0] || !named->children[1]) return nullptr;
        const FoldedValue bound = eval(*named->children[1], depth + 1, outside(ctx));
        if (bound.kind != FoldedValue::Int || bound.int_val < 0) return nullptr;
        types.assign(std::min(static_cast<std::size_t>(bound.int_val), given.size() - at), named->children[0].get());
    }
    auto list = std::make_unique<Node>();
    list->kind = NodeKind::InitList;
    list->start_loc = first->start_loc;
    list->end_loc = first->end_loc;
    for (std::size_t i = 0; i < types.size() && at < given.size(); ++i) {
        const Node* const c = clause_for_element(*types[i], given, at, made, depth + 1, ctx);
        if (!c) return nullptr;
        list->children.push_back(deep_copy(*c));
    }
    made.push_back(std::move(list));
    return made.back().get();
}

// The array of the type `type` that the list `init` makes, one item for each clause; an element without one is read as
// zero (`constant_subobject`).
ConstantSubobject array_object(const Node& type, const Node& init, int depth, const EvalCtx& ctx) {
    const Node* const t = type_named(&type);
    if (too_deep(depth) || init.kind != NodeKind::InitList || !t || t->children.empty() || !t->children[0]) return {};
    const Node& elem = *t->children[0];
    const bool scalar = is_scalar_type(elem);
    auto list = std::make_shared<Node>();
    list->kind = NodeKind::InitList;
    std::vector<const Node*> given;
    for (const NodePtr& clause : init.children) given.push_back(clause.get());
    std::vector<NodePtr> made;
    for (std::size_t at = 0; at < given.size();) {
        const std::size_t before = at;
        const Node* const clause = scalar && given[at] && given[at]->kind != NodeKind::DesignatedInit ? given[at++]
            : clause_for_element(elem, given, at, made, depth, ctx);
        if (!clause || at == before) return {};
        FoldedValue held;
        list->children.push_back(held_by_member(elem, *clause, depth + 1, ctx, held));
    }
    return {&type, list.get(), list};
}

// Is the value of `clause`, an item of a braced list, known and one that the builtin type
// `type` holds? Braces allow no narrowing ([dcl.init.list]/7).
bool holds_item(const Node& type, const Node& clause, int depth, const EvalCtx& ctx) {
    const Node* value = &clause;
    while (value->kind == NodeKind::InitList && value->children.size() == 1 && value->children[0])
        value = value->children[0].get();
    if (value->kind == NodeKind::InitList) return value->children.empty();
    const FoldedValue v = eval(*value, depth + 1, ctx);
    const auto kind = int_kind_of(type);
    if (v.kind == FoldedValue::Bool) return kind && int_kind_holds_value(*kind, v.bool_val ? 1 : 0, false, *ctx.ti);
    return kind && v.kind == FoldedValue::Int
        && int_kind_holds_value(*kind, v.int_val, !int_is_signed(v.ity, *ctx.ti), *ctx.ti);
}

// The object that the list `init` makes of an aggregate, or the same in parentheses: a member
// has the clause at its place or under its designator, else its default member initializer, else
// an empty list ([dcl.init.aggr]/5). One item per member, null for one whose value is not known
// here.
ConstantSubobject aggregate_object(const Node& type, const Node& init, int depth, const EvalCtx& ctx) {
    if (too_deep(depth) || volatile_object_type(&type)
        || (init.kind != NodeKind::InitList && init.kind != NodeKind::ArgList
            && init.kind != NodeKind::ParenExpr && init.kind != NodeKind::ParenGroup)) return {};
    const Declaration* cls = plain_class_of(&type);
    const Node* body = class_body_of(cls);
    if (!body || body->keyword_id == KeywordId::Union || has_virtual_base(*cls) || !is_aggregate_class(cls)) return {};
    for (const auto& m : body->children) {   // the members of an unnamed union take a clause too
        const Node* member = peel_member(m.get());
        if (member && member->kind == NodeKind::ClassDecl
            && (member->children.empty() || !member->children[0] || member->children[0]->kind != NodeKind::NameRef))
            return {};
    }
    const auto fields = own_data_members(cls);
    const std::size_t bases = cls->bases.size();   // each is an element, before the members ([dcl.init.aggr]/2.2)
    std::vector<const Node*> given = initializer_arguments(init);
    std::vector<const Node*> clauses(bases + fields.size(), nullptr);
    std::vector<NodePtr> made;
    if (init.kind == NodeKind::InitList
        && std::none_of(given.begin(), given.end(), [](const Node* c) { return !c || c->kind == NodeKind::DesignatedInit; })) {
        std::size_t at = std::min(bases, given.size());
        std::vector<const Node*> braced(given.begin(), given.begin() + static_cast<std::ptrdiff_t>(at));
        for (std::size_t i = 0; i < fields.size() && at < given.size(); ++i) {
            const Node* const decl = fields[i]->ast_node;
            const Node* const c = decl && !decl->children.empty() && decl->children[0]
                ? clause_for_element(*decl->children[0], given, at, made, depth, ctx) : nullptr;
            if (!c) return {};
            braced.push_back(c);
        }
        if (at < given.size()) return {};
        given = std::move(braced);
    }
    for (std::size_t i = 0; i < given.size(); ++i) {
        const Node* c = given[i];
        std::size_t at = i;
        if (c && c->kind == NodeKind::DesignatedInit) {
            if (c->children.size() != 2 || !c->children[0] || !c->children[1]) return {};
            for (at = 0; at < fields.size() && fields[at]->name != c->children[0]->text;) ++at;
            at += bases;
            c = c->children[1].get();
        }
        if (!c || at >= clauses.size()) return {};
        clauses[at] = c;
    }
    static const Node empty = [] {
        Node n;
        n.kind = NodeKind::InitList;
        return n;
    }();
    auto list = std::make_shared<Node>();
    list->kind = NodeKind::InitList;
    ConstexprFrame members;
    EvalCtx within = outside(ctx);
    within.params = &members;
    for (std::size_t i = 0; i < bases; ++i) {
        const auto base = std::make_shared<const Node>(name_of_class(*cls->bases[i], init));
        const Node* const clause = clauses[i];
        if (clause && clause->kind != NodeKind::InitList && !is_object_of(*clause, cls->bases[i])) return {};
        FoldedValue held;
        list->children.push_back(held_by_member(*base, clause ? *clause : empty, depth + 1, clause ? ctx : within, held));
    }
    clauses.erase(clauses.begin(), clauses.begin() + static_cast<std::ptrdiff_t>(bases));
    for (std::size_t i = 0; i < fields.size(); ++i) {
        const Node* decl = fields[i]->ast_node;
        if (!decl || decl->children.empty() || !decl->children[0]) return {};
        const Node& ft = *decl->children[0];
        // Without braces of its own a clause can begin the elements of this member.
        if (clauses[i] && !is_scalar_type(ft) && clauses[i]->kind != NodeKind::InitList && !is_string_for(ft, *clauses[i], *ctx.ti)
            && !is_object_of(*clauses[i], plain_class_of(&ft))) return {};
        FoldedValue held;
        if (decl->kind == NodeKind::BitFieldDecl) {
            list->children.push_back(nullptr);
        } else {
            const Node* own = decl->children.size() > 2 ? decl->children[2].get() : nullptr;
            list->children.push_back(clauses[i]
                ? held_by_member(ft, *clauses[i], depth + 1, ctx, held)
                : held_by_member(ft, own ? *own : empty, depth + 1, within, held));
        }
        members.emplace_back(decl, held);
        // What is no constant, or does not fit, makes no constant object.
        const Node* const builtin = clauses[i] ? nttp_param_builtin(ft) : nullptr;
        if (builtin && int_kind_of(*builtin) && decl->kind != NodeKind::BitFieldDecl
            && (init.kind == NodeKind::InitList ? !holds_item(*builtin, *clauses[i], depth, ctx)
                                                : held.kind == FoldedValue::None)) return {};
        // `D{x}` may copy or convert `x`.
        if (i == 0 && clauses[0] && given.size() == 1 && !list->children[bases]) return {};
    }
    return {&type, list.get(), list};
}

// Every parameter of `params` with what `args` gives it: converted to the declared type, or the object that a parameter of
// class type is or refers to. One without a known value has none, and a body that reads it is unknown. Its argument is a
// constant expression in a valid call. False: the call is not understood, or a number is not known.
std::optional<PunctuatorId> operator_of_assignment(PunctuatorId op);

// Does `arg`, given to a parameter `T&&`, make the object: `T{}`, `sizeof(T)`, `n + 1`? `std::move(x)` names one.
bool makes_a_temporary(const Node& arg) {
    const Node& e = *ast_helpers::peel_parens(&arg);
    switch (e.kind) {
        case NodeKind::IntegerLit: case NodeKind::BoolLit: case NodeKind::CharLit: case NodeKind::FloatLit:
        case NodeKind::SizeofExpr: case NodeKind::SizeofType: case NodeKind::InitList:
            return true;
        case NodeKind::BinaryOp:
            return !operator_of_assignment(e.punct_id) && e.punct_id != PunctuatorId::DotStar && e.punct_id != PunctuatorId::ArrowStar;
        case NodeKind::UnaryOp:
            return e.punct_id == PunctuatorId::Minus || e.punct_id == PunctuatorId::Plus || e.punct_id == PunctuatorId::Tilde
                || e.punct_id == PunctuatorId::LogicalNot;
        case NodeKind::CallExpr:
            return !e.children.empty() && e.children[0]
                && (e.children[0]->kind == NodeKind::BuiltinType || plain_class_of(e.children[0].get()));
        case NodeKind::CastExpr: case NodeKind::NamedCast:
            return !e.children.empty() && e.children[0] && e.children[0]->kind == NodeKind::BuiltinType;
        default:
            return false;
    }
}

bool bind_parameters(const Node& params, const std::vector<const Node*>& args, int depth, const EvalCtx& ctx,
                     const EvalCtx& declared, ConstexprFrame& bound) {
    // No statement reads what `...` takes.
    const bool ellipsis = !params.children.empty() && params.children.back()
        && params.children.back()->kind == NodeKind::VariadicEllipsis;
    const std::size_t declared_params = params.children.size() - (ellipsis ? 1 : 0);
    if (!ellipsis && declared_params < args.size()) return false;
    for (std::size_t i = 0; i < declared_params; ++i) {
        const Node* param = params.children[i].get();
        const bool omitted = i >= args.size();
        if (omitted && (!param || param->children.size() < 3)) return false;
        const Node* arg = omitted ? param->children[2].get() : args[i];
        const EvalCtx& ctx_of_arg = omitted ? declared : ctx;
        if (!param || !arg || param->kind != NodeKind::ParamDecl || param->is_pack
            || param->children.empty() || !param->children[0]
            || arg->kind == NodeKind::PackExpansion) return false;
        const Node& type = *param->children[0];
        const Node* const named = type_named(&type);
        // A parameter `const char s[]` is a pointer ([dcl.fct]/5).
        FoldedValue v = named && named->kind == NodeKind::ArrayType ? decayed(eval(*arg, depth, ctx_of_arg))
                                                                    : initialized(type, *arg, depth, ctx_of_arg);
        // A number that is not known makes the call unknown.
        const Node* const builtin = nttp_param_builtin(type);
        if (v.kind == FoldedValue::None && builtin && int_kind_of(*builtin)) return false;
        v.of_a_temporary = named && named->kind == NodeKind::ReferenceType && named->punct_id == PunctuatorId::LogicalAnd
            && makes_a_temporary(*arg);
        bound.emplace_back(param, std::move(v));
    }
    return true;
}

// The constructor of `cls` that `args` call, where the class has no template of one and every one that could take that
// many arguments has builtin parameters alone. `unknown`: more must be asked.
const Node* constructor_by_count(const Declaration& cls, const std::vector<const Node*>& args, bool& unknown) {
    const Node* chosen = nullptr;
    bool declares_constructor = false;
    for (const auto& m : class_body_of(&cls)->children) {
        const Node* const member = m ? peel_member(m.get()) : nullptr;
        if (!member) continue;
        unknown = unknown || (member->kind == NodeKind::TemplateDecl && template_wraps_ctor(*member))
            || member->kind == NodeKind::UsingDecl;
        if (!is_ctor_node(*member)) continue;
        declares_constructor = true;
        const Node* params = nullptr;
        for (const auto& c : member->children)
            if (c && c->kind == NodeKind::ParamList) params = c.get();
        if (!params) {
            unknown = true;
            continue;
        }
        bool builtin = true;
        std::size_t required = 0;
        for (const auto& p : params->children) {
            if (!p || p->kind != NodeKind::ParamDecl || p->is_pack || p->children.empty()
                || !p->children[0] || !nttp_param_builtin(*p->children[0])) builtin = false;
            if (!p || p->children.size() < 3) ++required;
        }
        if (args.size() < required || args.size() > params->children.size()) continue;
        if (!builtin || chosen || (!member->is_defaulted && member->kind != NodeKind::CtorDef)) unknown = true;
        chosen = member;
    }
    if (!chosen && (declares_constructor || !args.empty())) unknown = true;
    return chosen;
}

bool declared_constexpr(const Node& cls_body, const Node& ctor) {
    for (const auto& m : cls_body.children)
        if (m && m->kind == NodeKind::DeclModifierList && peel_member(m.get()) == &ctor)
            return std::any_of(m->children.begin(), m->children.end(), [](const NodePtr& c) {
                return c && c->kind == NodeKind::TokenKw
                    && (c->keyword_id == KeywordId::Constexpr || c->keyword_id == KeywordId::Consteval); });
    return false;
}

// #3339 — the object `type(args)` / `type{args}` makes through a constexpr
// constructor: the bases and the members in the order of their declarations, each by its mem-initializer or its default
// member initializer, and then the statements of the body.
ConstantSubobject constructed_object(const Node& type, const std::vector<const Node*>& args,
                                     int depth, const EvalCtx& ctx) {
    if (too_deep(depth) || volatile_object_type(&type))
        return {};
    const Declaration* cls = plain_class_of(&type);
    const Node* body = class_body_of(cls);
    if (!body || body->keyword_id == KeywordId::Union || has_virtual_base(*cls)
        || is_aggregate_class(cls)) return {};
    if (std::any_of(args.begin(), args.end(), [](const Node* a) { return !a || a->kind == NodeKind::PackExpansion; })) return {};
    bool unknown = false;
    const Node* chosen = constructor_by_count(*cls, args, unknown);
    Scope* scope = nullptr;
    SelectedDefinition def;
    if (unknown) {
        if (!ctx.symbols) return {};
        def = constexpr_constructor(*ctx.symbols, *cls, args, written_in(ctx));
        const Declaration* const f = def.function;
        chosen = def.tree ? def.tree.get() : f ? f->ast_node.get() : nullptr;
        if (!chosen || (f && ((!f->is_constexpr && !f->is_consteval && !chosen->is_defaulted) || class_with_member(*f) != cls))) return {};
        scope = def.tree ? def.scopes.front().get() : f->introduced_scope;
        if (chosen->is_defaulted && !args.empty()) {   // a copy
            if (copies_by_constructor(cls)) return {};
            const ConstantSubobject from = constant_subobject(*args[0], depth + 1, ctx);
            return plain_class_of(from.type) == cls ? copy_of(from) : ConstantSubobject{};
        }
    } else if (chosen && !chosen->is_defaulted && !declared_constexpr(*body, *chosen)) return {};
    if (chosen && !chosen->is_defaulted && chosen->kind != NodeKind::CtorDef) return {};
    ConstexprFrame bound;
    const Node *inits = nullptr, *statements = nullptr;
    for (std::size_t k = 0; chosen && k < chosen->children.size(); ++k) {
        const Node* c = chosen->children[k].get();
        if (!c) continue;
        if (c->kind == NodeKind::MemInitList) inits = c;
        else if (c->kind == NodeKind::Block) statements = c;
        else if (c->kind == NodeKind::ParamList && !bind_parameters(*c, args, depth, ctx, outside(ctx, scope), bound)) return {};
    }
    const std::size_t bases = cls->bases.size();
    const auto fields = own_data_members(cls);
    std::vector<const Node*> own(bases + fields.size(), nullptr);
    EvalCtx within = outside(ctx, scope);
    const Node* delegated = nullptr;
    for (std::size_t k = 0; inits && k < inits->children.size(); ++k) {
        const Node* mi = inits->children[k].get();
        if (!mi || mi->kind != NodeKind::MemInit || mi->children.size() != 2
            || !mi->children[0] || !mi->children[1]) return {};
        std::size_t at = 0;
        while (at < fields.size() && fields[at]->name != mi->children[0]->text) ++at;
        if (at == fields.size()) {
            const Declaration* const named = plain_class_of(mi->children[0].get());
            const auto base = std::find(cls->bases.begin(), cls->bases.end(), named);
            if (named && named == cls) delegated = mi->children[1].get();
            else if (!named || base == cls->bases.end()) return {};
            else own[static_cast<std::size_t>(base - cls->bases.begin())] = mi->children[1].get();
        } else own[bases + at] = mi->children[1].get();
    }
    FoldedValue self;
    if (delegated) {
        within.params = &bound;
        self = object_value(constructed_object(type, initializer_arguments(*delegated), depth + 1, within));
        if (self.kind == FoldedValue::None) return {};
    } else {
        auto list = std::make_shared<Node>();
        list->kind = NodeKind::InitList;
        for (std::size_t i = 0; i < bases; ++i) {
            static const Node nothing = [] {
                Node n;
                n.kind = NodeKind::ArgList;
                return n;
            }();
            const auto base = std::make_shared<const Node>(name_of_class(*cls->bases[i], type));
            within.params = &bound;
            FoldedValue held;
            list->children.push_back(held_by_member(*base, own[i] ? *own[i] : nothing, depth + 1, within, held));
        }
        // A mem-initializer reads the parameters and the members before its own, a default member
        // initializer the members ([class.base.init]/13.3).
        ConstexprFrame members;
        for (std::size_t i = 0; i < fields.size(); ++i) {
            const Node* decl = fields[i]->ast_node;
            if (!decl || decl->children.empty() || !decl->children[0]) return {};
            const Node* const written = own[bases + i];
            const Node* src = written ? written : decl->children.size() > 2 ? decl->children[2].get() : nullptr;
            ConstexprFrame frame = members;
            if (written) frame.insert(frame.end(), bound.begin(), bound.end());
            within.params = &frame;
            // `a()` and `a(x)` as the lists they are for a scalar.
            NodePtr item;
            if (written && src->kind != NodeKind::InitList && is_scalar_type(*decl->children[0])) {
                item = deep_copy(*src);
                item->kind = NodeKind::InitList;
                src = item.get();
            }
            FoldedValue held;
            if (!src && !is_scalar_type(*decl->children[0])) held = object_value(default_initialized(*decl->children[0], depth, within));
            list->children.push_back(decl->kind == NodeKind::BitFieldDecl ? nullptr
                : src ? held_by_member(*decl->children[0], *src, depth + 1, within, held) : literal_of(held, *decl, *ctx.ti));
            members.emplace_back(decl, held);
        }
        const Node* const init = list.get();
        self = object_value({&type, init, std::move(list)});
    }
    if (statements && !statements->children.empty()) {
        within.params = &bound;
        within.self = &self;
        within.this_class = cls;
        FoldedValue nothing;
        int budget = 512;
        if (exec_constexpr_stmt(*statements, bound, depth + 1, within, nothing, budget) != StmtResult::Next) return {};
    }
    return self.kind == FoldedValue::Object ? self.held->object : ConstantSubobject{};
}

// The arguments an object's initializer passes to its constructor.
std::vector<const Node*> initializer_arguments(const Node& init) {
    if (init.kind == NodeKind::ParenGroup && init.children.size() == 1 && init.children[0]
        && init.children[0]->kind == NodeKind::ArgList) return initializer_arguments(*init.children[0]);
    if (init.kind != NodeKind::InitList && init.kind != NodeKind::ArgList
        && init.kind != NodeKind::ParenExpr) return {&init};
    std::vector<const Node*> out;
    for (const auto& c : init.children) out.push_back(c.get());
    return out;
}

std::size_t frame_slot(const std::vector<std::pair<const Node*, FoldedValue>>& frame, const Node& name);

const Node& zero_literal() {
    static const Node zero = [] {
        Node z;
        z.kind = NodeKind::IntegerLit;
        z.text = "0";
        z.int_value = 0;
        return z;
    }();
    return zero;
}

// How many elements the array `o` has, where that is known.
std::optional<std::int64_t> array_bound(const ConstantSubobject& o, int depth, const EvalCtx& ctx) {
    const Node* const type = type_named(o.type);
    if (type->children.size() > 1 && type->children[1]) {
        const FoldedValue bound = eval(*type->children[1], depth + 1, outside(ctx));
        return bound.kind == FoldedValue::Int ? std::optional<std::int64_t>(bound.int_val) : std::nullopt;
    }
    if (const Node* const text = string_for_array(*type->children[0], *o.init, *ctx.ti))
        return static_cast<std::int64_t>(text->text.size() / ctx.ti->int_rep(ast_literals::encoding_kind(*text)).size + 1);
    return static_cast<std::int64_t>(o.init->children.size());
}

// #3106 — [expr.sub]/1, [expr.const]/5: an element of a constexpr array is the clause at its index. A negative index or one
// past the bound has no element.
ConstantSubobject element_of(const ConstantSubobject& object, std::int64_t i, int depth, const EvalCtx& ctx) {
    if (!is_array(object) || volatile_object_type(object.type) || i < 0) return {};
    const Node* const type = type_named(object.type);
    if (type->children.empty() || !type->children[0]) return {};
    const Node* const elem = type->children[0].get();
    if (volatile_object_type(elem)) return {};
    const Node* const text = string_for_array(*elem, *object.init, *ctx.ti);
    if (!text && object.init->kind != NodeKind::InitList) return {};
    const std::size_t unit = text ? ctx.ti->int_rep(ast_literals::encoding_kind(*text)).size : 1;
    if (text && static_cast<std::uint64_t>(i) < text->text.size() / unit) {
        const auto character = std::make_shared<Node>();
        character->kind = NodeKind::CharLit;
        character->keyword_id = text->keyword_id;
        character->text = text->text.substr(static_cast<std::size_t>(i) * unit, unit);
        return {elem, character.get(), character, object.made_type};
    }
    if (text && static_cast<std::uint64_t>(i) == text->text.size() / unit) return {elem, &zero_literal(), nullptr, object.made_type};
    if (text || static_cast<std::uint64_t>(i) >= object.init->children.size()) {
        // [dcl.init.aggr]/5.2 — an element with no clause is
        // copy-initialized from an empty initializer list: a scalar
        // element is value-initialized, 0 ([dcl.init.list]/3.11).
        // Past the bound there is no element at all.
        if (type->children.size() < 2 || !type->children[1]) return {};
        const std::optional<std::int64_t> bound = array_bound(object, depth, ctx);
        if (!bound || i >= *bound) return {};
        if (is_scalar_type(*elem)) return {elem, &zero_literal(), nullptr, object.made_type};
        static const Node nothing = [] {
            Node n;
            n.kind = NodeKind::InitList;
            return n;
        }();
        ConstantSubobject o = object_of(*elem, nothing, depth + 1, outside(ctx));
        if (o.init) o.made_type = object.made_type;
        return o;
    }
    const Node* clause = object.init->children[static_cast<std::size_t>(i)].get();
    if (!clause || clause->kind == NodeKind::DesignatedInit) return {};
    return {elem, clause, object.built, object.made_type};
}

// What the pointer `p` points to.
ConstantSubobject pointee(const FoldedValue& p, int depth, const EvalCtx& ctx) {
    if (p.kind != FoldedValue::Address) return {};
    return p.held->index < 0 ? p.held->object : element_of(p.held->object, p.held->index, depth, ctx);
}

std::optional<std::int64_t> index_value(const FoldedValue& v) {
    return v.kind == FoldedValue::Bool ? std::optional<std::int64_t>(v.bool_val)
        : v.kind == FoldedValue::Int ? std::optional<std::int64_t>(v.int_val) : std::nullopt;
}

// Does `e` name a member of the object of `this`, where no declaration of the function has the name?
bool may_name_own_member(const Node& e, const EvalCtx& ctx) {
    return e.kind == NodeKind::NameRef && this_object(ctx)
        && (!e.resolved_decl || (e.resolved_decl->kind == DeclKind::Variable && !e.resolved_decl->is_static_member));
}

// The object that `expr` names or makes, a scalar member or element too. #3339 — also a prvalue of a class, `T{1}` / `T(1)`.
ConstantSubobject constant_subobject(const Node& expr, int depth, const EvalCtx& ctx) {
    if (too_deep(depth)) return {};
    if (const FoldedValue* const v = known_value(expr, ctx))
        return v->kind == FoldedValue::Object ? v->held->object : ConstantSubobject{};
    if (expr.kind == NodeKind::ParenExpr && expr.children.size() == 1
        && expr.children[0]) return constant_subobject(*expr.children[0], depth + 1, ctx);
    if (expr.kind == NodeKind::SubscriptExpr) {
        if (expr.children.size() != 2 || !expr.children[0] || !expr.children[1]) return {};
        const FoldedValue base = eval(*expr.children[0], depth + 1, ctx);
        if (base.kind != FoldedValue::Address && (base.kind != FoldedValue::Object || !is_array(base.held->object))) return {};
        const std::optional<std::int64_t> i = index_value(eval(*expr.children[1], depth + 1, ctx));
        if (!i || (base.kind == FoldedValue::Address && base.held->index < 0)) return {};
        return element_of(base.held->object, base.kind == FoldedValue::Address ? base.held->index + *i : *i, depth, ctx);
    }
    const ConstantSubobject* const self = this_object(ctx);
    const auto is_this = [](const Node& e) { return ast_helpers::peel_parens(&e)->kind == NodeKind::ThisExpr; };
    if (expr.kind == NodeKind::UnaryOp && expr.punct_id == PunctuatorId::Star && expr.children.size() == 1 && expr.children[0]) {
        if (is_this(*expr.children[0])) return self ? *self : ConstantSubobject{};
        return expr.resolved_decl ? ConstantSubobject{} : pointee(decayed(eval(*expr.children[0], depth + 1, ctx)), depth, ctx);
    }
    if (expr.kind != NodeKind::MemberAccess) {
        const FoldedValue v = eval(expr, depth, ctx);
        if (v.kind == FoldedValue::Object || v.kind == FoldedValue::None) return v.held ? v.held->object : ConstantSubobject{};
        // `k` of a scalar type, what `&k` points to
        const Declaration* const d = expr.kind == NodeKind::NameRef || expr.kind == NodeKind::QualifiedName ? constant_name_decl(expr) : nullptr;
        if (!d || d->kind != DeclKind::Variable || !d->is_constexpr || !d->ast_node || d->ast_node->kind != NodeKind::VarDecl) return {};
        const std::shared_ptr<const Node> value = literal_of(v, expr, *ctx.ti);
        return value ? ConstantSubobject{d->ast_node->children[0].get(), value.get(), value} : ConstantSubobject{};
    }
    if (expr.children.size() != 2 || !expr.children[0] || !expr.children[1]) return {};
    if (expr.punct_id == PunctuatorId::Arrow)
        return member_subobject(is_this(*expr.children[0]) ? (self ? *self : ConstantSubobject{})
                                    : pointee(eval(*expr.children[0], depth + 1, ctx), depth, ctx),
                                expr.children[1]->text, ctx);
    return member_subobject(constant_subobject(*expr.children[0], depth + 1, ctx),
                            expr.children[1]->text, ctx);
}

// `object.name`
NodePtr member_of(NodePtr object, const Node& name) {
    if (!object) return nullptr;
    auto n = std::make_unique<Node>();
    n->kind = NodeKind::MemberAccess;
    n->punct_id = PunctuatorId::Dot;
    n->start_loc = name.start_loc;
    n->end_loc = name.end_loc;
    n->children.push_back(std::move(object));
    n->children.push_back(deep_copy(name));
    return n;
}

// The object that `e` names, as a name of constants alone (`HeldValue::designated`); null where it has none.
NodePtr designator_of(const Node& e, int depth, const EvalCtx& ctx) {
    if (too_deep(depth)) return nullptr;
    const auto copied = [](const std::shared_ptr<const Node>& at) { return at ? deep_copy(*at) : nullptr; };
    const auto pointed = [&](const FoldedValue& p) -> NodePtr {
        if (p.kind != FoldedValue::Address || !p.held->designated) return nullptr;
        return p.held->index < 0 ? deep_copy(*p.held->designated) : subscript_of(*p.held->designated, p.held->index, *ctx.ti);
    };
    const auto is_this = [](const Node& o) { return ast_helpers::peel_parens(&o)->kind == NodeKind::ThisExpr; };
    const Node* const first = e.children.empty() ? nullptr : e.children[0].get();
    switch (e.kind) {
        case NodeKind::ParenExpr: return first ? designator_of(*first, depth + 1, ctx) : nullptr;
        case NodeKind::StringLit: return e.ud_suffix.empty() ? deep_copy(e) : nullptr;
        case NodeKind::NameRef:
        case NodeKind::QualifiedName: {
            if (ctx.params)
                if (const std::size_t at = frame_slot(*ctx.params, e); at < ctx.params->size()) {
                    const FoldedValue& v = (*ctx.params)[at].second;
                    return v.kind == FoldedValue::Object ? copied(v.held->designated) : nullptr;
                }
            if (may_name_own_member(e, ctx) && member_subobject(*this_object(ctx), e.text, ctx).type)
                return member_of(copied(ctx.self->held->designated), e);
            const Declaration* const d = constant_name_decl(e);
            // (A variable of a function has no name outside of it.)
            if (!d || d->kind != DeclKind::Variable || !d->ast_node || d->ast_node->kind != NodeKind::VarDecl
                || d->ast_node->children.empty() || !d->owning_scope
                || !(scope_pred::is_namespace_like(d->owning_scope) || (scope_pred::is_class(d->owning_scope) && d->is_static_member)))
                return nullptr;
            const Node* const type = type_named(d->ast_node->children[0].get());
            if (type && type->kind == NodeKind::ReferenceType) {
                const Node* const init = constant_var_initializer(e);
                return init ? designator_of(*init, depth + 1, outside(ctx)) : nullptr;
            }
            auto n = std::make_unique<Node>();
            n->kind = NodeKind::NameRef;
            n->text = d->name;
            n->start_loc = e.start_loc;
            n->end_loc = e.end_loc;
            n->resolved_decl = const_cast<Declaration*>(d);
            return n;
        }
        case NodeKind::UnaryOp:
            if (e.punct_id != PunctuatorId::Star || !first || e.resolved_decl) return nullptr;
            if (is_this(*first)) return ctx.self && this_object(ctx) ? copied(ctx.self->held->designated) : nullptr;
            return pointed(decayed(eval(*first, depth + 1, ctx)));
        case NodeKind::MemberAccess:
            if (e.children.size() != 2 || !first || !e.children[1] || e.children[1]->kind != NodeKind::NameRef) return nullptr;
            if (e.punct_id != PunctuatorId::Arrow) return member_of(designator_of(*first, depth + 1, ctx), *e.children[1]);
            if (is_this(*first)) return this_object(ctx) ? member_of(copied(ctx.self->held->designated), *e.children[1]) : nullptr;
            return member_of(pointed(eval(*first, depth + 1, ctx)), *e.children[1]);
        case NodeKind::SubscriptExpr: {
            if (e.children.size() != 2 || !first || !e.children[1]) return nullptr;
            const FoldedValue base = decayed(eval(*first, depth + 1, ctx));
            const std::optional<std::int64_t> i = base.kind == FoldedValue::Address && base.held->index >= 0 && base.held->designated
                ? index_value(eval(*e.children[1], depth + 1, ctx)) : std::nullopt;
            return i && base.held->index + *i >= 0 ? subscript_of(*base.held->designated, base.held->index + *i, *ctx.ti) : nullptr;
        }
        default: return nullptr;
    }
}

// The value of the object `o`, which `e` names: of a class or an array the object itself.
FoldedValue value_of(const ConstantSubobject& o, const Node& e, int depth, const EvalCtx& ctx) {
    if (!o.type || !o.init) return {};
    if (!is_scalar_type(*o.type)) return object_value(o, designator_of(e, depth, ctx));
    // The KEY leg keeps the name of a constant of an enumeration (see `EnumLeg`).
    if (ctx.leg != EnumLeg::Any && enum_decl_of_type(o.type) && !ctx.params) return {};
    return read_constant(*o.type, *o.init, depth, ctx);
}

// The non-static data member `name` of the proven constant aggregate
// `object` (#2711: also the implicit `this->name` of a constexpr member
// function called on such an object).
ConstantSubobject member_subobject(const ConstantSubobject& object, std::string_view name, const EvalCtx& ctx) {
    if (!object.type || !object.init || object.init->kind != NodeKind::InitList
        || volatile_object_type(object.type)) return {};
    const Declaration* const cls = plain_class_of(object.type);
    const Node* body = class_body_of(cls);
    if (!body || body->keyword_id == KeywordId::Union || (!object.built && (!cls->bases.empty() || !is_aggregate_class(cls)))) return {};
    const auto fields = own_data_members(cls);
    const std::size_t bases = cls->bases.size();
    if (bases + fields.size() != object.init->children.size()) return {};
    for (std::size_t i = 0; i < fields.size(); ++i) {
        const Declaration* f = fields[i];
        const Node* decl = f->ast_node;
        const Node* clause = object.init->children[bases + i].get();
        if (object.built && f->name != name) continue;
        if (!decl || decl->kind == NodeKind::BitFieldDecl || decl->children.empty()
            || !decl->children[0] || !clause || clause->kind == NodeKind::DesignatedInit)
            return {};
        const Node* ft = decl->children[0].get();
        // Any preceding compound element needs its own braces: otherwise
        // this clause can belong to a subobject through brace elision.
        if (!object.built && !nttp_param_builtin(*ft) && clause->kind != NodeKind::InitList
            && !is_string_for(*ft, *clause, *ctx.ti)) return {};
        if (f->name == name) {
            if (f->is_mutable_member || volatile_object_type(ft)) return {};
            return {ft, clause, object.built, object.made_type};
        }
    }
    ConstantSubobject inherited;
    for (std::size_t i = 0; i < bases; ++i) {
        if (!object.init->children[i]) return {};
        const auto type = std::make_shared<const Node>(name_of_class(*cls->bases[i], *object.type));
        ConstantSubobject found = member_subobject({type.get(), object.init->children[i].get(), object.built, type}, name, ctx);
        if (found.type && inherited.type) return {};
        if (found.type) inherited = std::move(found);
    }
    return inherited;
}

// #2893 — the operand of `sizeof` / `alignof` without its parentheses.
const Node* peel_sizeof_parens(const Node* n) {
    while (n && n->kind == NodeKind::ParenExpr && n->children.size() == 1)
        n = n->children[0].get();
    return n;
}

// #2893 — an enum-base as written (`enum_underlying_type` returns it
// so): through the aliases its pins name (`enum E : u8` with `typedef
// unsigned char u8;`) to the type itself — bounded, an alias chain is
// data. An unpinned name stays, and the caller's size question refuses.
const Node* through_pinned_aliases(const Node* t) {
    for (int hop = 0; t && hop < kArgReductionBackstop; ++hop) {
        t = ast_helpers::peel_cv(t);
        if (!t || t->kind == NodeKind::BuiltinType) return t;
        const Declaration* d = t->resolved_decl;
        if (!d && t->kind == NodeKind::QualifiedName && !t->children.empty()
            && t->children.back()) {
            d = t->children.back()->resolved_decl;
        }
        const Node* tgt = (d && d->ast_node)
            ? ast_helpers::alias_target_of(*d->ast_node) : nullptr;
        if (!tgt) return t;
        t = tgt;
    }
    return t;
}

// #1852 — the exact type of an integral or `bool` PRVALUE expression
// built from literals and built-in operators alone, the operand shapes
// `sizeof (0 ? 'a' : 1L)` / `sizeof (1 + 2L)` / `sizeof -true` take: a
// literal's own type ([lex.icon]/3, [lex.ccon], [lex.bool]), `+ - ~` the
// promoted operand ([expr.unary.op]/7-10), `!` and the comparisons `bool`,
// the arithmetic operators the usual arithmetic conversions
// ([expr.arith.conv]), a shift its promoted LEFT operand ([expr.shift]/1),
// a conditional the common type of its arms ([expr.cond]/7), a comma its
// right operand, a cast to a builtin integral type that type. Unlike
// `eval`'s `ity` (which is PROMOTED), `sizeof ('a')` must read `char`.
// Anything else — a name (its declared type is another question), an
// operator the resolver pinned to a function (a call), a floating
// operand — has no answer here.
std::optional<IntKind> prvalue_int_kind(const Node& e, const target::TargetInfo& ti,
                                        int depth = 0) {
    if (too_deep(depth) || e.is_dependent) return std::nullopt;
    auto child = [&](std::size_t i) -> std::optional<IntKind> {
        if (i >= e.children.size() || !e.children[i]) return std::nullopt;
        return prvalue_int_kind(*e.children[i], ti, depth + 1);
    };
    switch (e.kind) {
        case NodeKind::IntegerLit:
            return integer_literal_kind_of(e, ti);
        case NodeKind::CharLit:
            if (!e.ud_suffix.empty()) return std::nullopt;
            return character_literal_kind_of(e);
        case NodeKind::BoolLit:
            return IntKind::Bool;
        case NodeKind::ParenExpr:
            return e.children.size() == 1 ? child(0) : std::nullopt;
        case NodeKind::CommaExpr:
            if (e.resolved_decl || e.children.empty()) return std::nullopt;
            return child(e.children.size() - 1);
        case NodeKind::UnaryOp: {
            if (e.children.size() != 1 || e.resolved_decl) return std::nullopt;
            const std::optional<IntKind> k = child(0);
            if (!k) return std::nullopt;
            if (e.punct_id == PunctuatorId::LogicalNot) return IntKind::Bool;
            if (e.punct_id == PunctuatorId::Plus || e.punct_id == PunctuatorId::Minus
                || e.punct_id == PunctuatorId::Tilde)
                return promoted_int_kind(*k, ti);
            return std::nullopt;
        }
        case NodeKind::BinaryOp: {
            if (e.children.size() != 2 || e.resolved_decl) return std::nullopt;
            const std::optional<IntKind> l = child(0);
            const std::optional<IntKind> r = child(1);
            if (!l || !r) return std::nullopt;
            switch (e.punct_id) {
                case PunctuatorId::Less: case PunctuatorId::Greater:
                case PunctuatorId::LessEqual: case PunctuatorId::GreaterEqual:
                case PunctuatorId::Equal: case PunctuatorId::NotEqual:
                case PunctuatorId::LogicalAnd: case PunctuatorId::LogicalOr:
                    return IntKind::Bool;
                case PunctuatorId::LeftShift: case PunctuatorId::RightShift:
                    return promoted_int_kind(*l, ti);
                case PunctuatorId::Plus: case PunctuatorId::Minus:
                case PunctuatorId::Star: case PunctuatorId::Slash:
                case PunctuatorId::Percent: case PunctuatorId::Amp:
                case PunctuatorId::Pipe: case PunctuatorId::Caret:
                    return usual_arithmetic_int_kind(*l, *r, ti);
                default:
                    return std::nullopt;
            }
        }
        case NodeKind::TernaryExpr: {
            if (e.children.size() != 3 || !child(0)) return std::nullopt;
            const std::optional<IntKind> a = child(1);
            const std::optional<IntKind> b = child(2);
            if (!a || !b) return std::nullopt;
            if (*a == *b) return a;
            return usual_arithmetic_int_kind(*a, *b, ti);
        }
        case NodeKind::NamedCast:
        case NodeKind::CastExpr: {
            if (e.kind == NodeKind::NamedCast && e.keyword_id != KeywordId::StaticCast)
                return std::nullopt;
            if (e.children.size() != 2 || !e.children[0]) return std::nullopt;
            // `static_cast<decltype(auto(3L + 1))>(x)`
            const Node& to = *e.children[0];
            if (to.kind == NodeKind::DecltypeExpr && to.children.size() == 1 && to.children[0])
                return prvalue_int_kind(*to.children[0], ti, depth + 1);
            const Node* t = nttp_param_builtin(to);
            return t ? int_kind_of(*t) : std::nullopt;
        }
        case NodeKind::CallExpr: {   // `long(3)`, `auto(3L)`
            const Node* const to = value_category::functional_cast_target(e);
            if (!to || e.children[1]->children.size() != 1 || !e.children[1]->children[0]) return std::nullopt;
            if (ast_helpers::is_auto_builtin(*to)) return prvalue_int_kind(*e.children[1]->children[0], ti, depth + 1);
            const Node* const t = nttp_param_builtin(*to);
            return t ? int_kind_of(*t) : std::nullopt;
        }
        default:
            return std::nullopt;
    }
}

// #2893 — the operand of `+e` / `-e` / `~e` (an operand these promote,
// [expr.unary.op]/7-10), or null.
const Node* promoting_unary_operand(const Node& n) {
    if (n.kind != NodeKind::UnaryOp || n.children.size() != 1 || !n.children[0])
        return nullptr;
    if (n.punct_id != PunctuatorId::Plus && n.punct_id != PunctuatorId::Minus
        && n.punct_id != PunctuatorId::Tilde) {
        return nullptr;
    }
    return peel_sizeof_parens(n.children[0].get());
}

// #2893 — [dcl.enum]/5: prior to the closing brace an enumerator of an
// enumeration with a fixed underlying type has that type; of one with
// none, the type of its initializing value. `sizeof` / `alignof` (`n`)
// of such an enumerator of the list being folded (`ctx.siblings`), or
// of `+e` / `-e` / `~e` of it; `in_list` is set for any operand naming
// one. The unfixed type is read only where the folder knows it exactly:
// an integer literal initializer (an integer literal's type, which no
// promotion changes) and the first enumerator with none (`int`). Any
// other answers -1, and so does a sibling not declared yet
// ([basic.scope.pdecl]/3): the fold then refuses, loud.
std::int64_t listed_enumerator_sizeof(const Node& n, const EvalCtx& ctx,
                                      bool& in_list) {
    in_list = false;
    if (!ctx.siblings || !ctx.sibling_vals || n.children.size() != 1
        || !n.children[0]) {
        return -1;
    }
    const Node* op = peel_sizeof_parens(n.children[0].get());
    if (!op) return -1;
    const Node* from = promoting_unary_operand(*op);
    if (from) op = from;
    // The sibling the operand names: as the value arm of `eval` reads
    // one — an unqualified name spelled like a declared sibling (the
    // resolver leaves one in a scoped enumeration's own list unpinned)
    // — or through its pin, which may also reach a LATER sibling.
    const std::vector<const Node*>& sibs = *ctx.siblings;
    std::size_t k = sibs.size();
    if (op->kind == NodeKind::NameRef && !op->text.empty()) {
        for (std::size_t j = std::min(ctx.declared, sibs.size()); j-- > 0;) {
            const Node* sib = sibs[j];
            if (sib && !sib->children.empty() && sib->children[0]
                && sib->children[0]->kind == NodeKind::NameRef
                && sib->children[0]->text == op->text) {
                k = j;
                break;
            }
        }
    }
    if (k == sibs.size()) {
        const Declaration* d = op->resolved_decl;
        if (!d && op->kind == NodeKind::QualifiedName && !op->children.empty()
            && op->children.back()) {
            d = op->children.back()->resolved_decl;
        }
        if (!d || d->kind != DeclKind::Enumerator || !d->ast_node) return -1;
        k = 0;
        while (k < sibs.size() && sibs[k] != d->ast_node) ++k;
        if (k == sibs.size()) return -1;
    }
    in_list = true;
    if (k >= ctx.declared || k >= ctx.sibling_vals->size()) return -1;
    const target::TargetInfo& ti = *ctx.ti;
    std::optional<IntKind> kind;
    const Node* ed = ctx.enum_decl;
    if (ed && !is_unfixed_enum(*ed)) {
        kind = fixed_enum_kind(*ed, ti);
    } else if (ed) {
        const Node* init = peel_sizeof_parens(enumerator_init(*sibs[k]));
        const FoldedValue& v = (*ctx.sibling_vals)[k];
        if (init && init->kind == NodeKind::IntegerLit
            && init->ud_suffix.empty() && v.kind == FoldedValue::Int) {
            kind = v.ity;
        } else if (!init && k == 0) {
            kind = IntKind::Int;
        }
    }
    if (!kind) return -1;
    if (from) kind = promoted_int_kind(*kind, ti);
    const target::ScalarRep r = ti.int_rep(*kind);
    if (!r.size) return -1;
    return n.keyword_id == KeywordId::Alignof ? asked_alignment(n, r.size, r.align) : r.size;
}

// The values `read_constant` gave, by the initializer. Without them
// `Fib<40>::value`, whose initializer names two earlier ones, folded each of
// them again at every use: 2^n reads.
//
// An integer or a `bool` is final, as in `EnumListMemo` above; one that was read
// with a query for sizes or calls is no answer for a read that has none. "No value" is
// not: the tree may still be unfinished, and the reads below stop at
// `kMaxNameFoldDepth`. It is kept for the outermost read that gave it
// (nothing changes the tree in between), for the same two queries, and for a
// use at the same depth or deeper, which could not have got further.
struct ConstantReadMemo {
    NodeKey type;                  // what the value was converted to
    FoldedValue value{};
    bool with_sizes = false;       // the queries that the value was read with
    bool with_definitions = false;
    std::uint64_t none_read = 0;   // the outermost read that gave no value
    int none_depth = 0;
    const void* sizes = nullptr;
    const void* definitions = nullptr;
};
std::unordered_map<NodeKey, ConstantReadMemo, NodeKeyHash> g_constant_read_memo[2];
const target::TargetInfo* g_constant_read_memo_target = nullptr;
std::uint64_t g_constant_outer_read = 0;
int g_constant_read_nesting = 0;

FoldedValue read_constant_anew(const Node& type, const Node& init,
                               int depth, const EvalCtx& ctx, Scope* written_in);

// `written_in`: the class of a static member, whose names the initializer means before they are resolved.
FoldedValue read_constant(const Node& type, const Node& init,
                          int depth, const EvalCtx& ctx, Scope* written_in) {
    if (too_deep(depth)) return {};
    if (init.kind == NodeKind::IntegerLit || init.kind == NodeKind::BoolLit || init.kind == NodeKind::CharLit
        || init.kind == NodeKind::NullPtrLit) return read_constant_anew(type, init, depth, ctx, written_in);
    if (g_constant_read_memo_target != ctx.ti) {
        g_constant_read_memo[0].clear();
        g_constant_read_memo[1].clear();
        g_constant_read_memo_target = ctx.ti;
    }
    auto& memo = g_constant_read_memo[ctx.leg == EnumLeg::Any ? 1 : 0];
    const NodeKey key(&init);
    const NodeKey type_key(&type);
    const void* const sizes = ctx.sizeof_query;
    const void* const definitions = ctx.selected_definition;
    if (const auto it = memo.find(key); it != memo.end() && it->second.type == type_key) {
        const ConstantReadMemo& m = it->second;
        if (m.value.kind != FoldedValue::None && (sizes || !m.with_sizes)
            && (definitions || !m.with_definitions)) return m.value;
        if (g_constant_read_nesting > 0 && m.none_read == g_constant_outer_read
            && depth >= m.none_depth && m.sizes == sizes && m.definitions == definitions) return {};
    }
    if (g_constant_read_nesting == 0) ++g_constant_outer_read;
    const std::uint64_t read = g_constant_outer_read;
    struct Nest {
        Nest() { ++g_constant_read_nesting; }
        ~Nest() { --g_constant_read_nesting; }
    };
    FoldedValue v;
    {
        Nest nest;
        v = read_constant_anew(type, init, depth, ctx, written_in);
    }
    ConstantReadMemo& m = memo.try_emplace(key, ConstantReadMemo{type_key}).first->second;
    if (!(m.type == type_key)) m = ConstantReadMemo{type_key};
    if (v.kind != FoldedValue::None) {
        m.value = v;
        m.with_sizes = sizes;
        m.with_definitions = definitions;
    } else {
        m.none_read = read;
        m.none_depth = depth;
        m.sizes = sizes;
        m.definitions = definitions;
    }
    return v;
}

FoldedValue read_constant_anew(const Node& type, const Node& init,
                               int depth, const EvalCtx& ctx, Scope* written_in) {
    // `constexpr int k = sizeof(C);`, `constexpr int k = sz<char>();`
    EvalCtx fresh = outside(ctx, written_in);
    fresh.substituted = written_in && written_in->owning_decl && written_in->owning_decl->is_specialization;
    return initialized(type, init, depth + 1, fresh);
}

// The same for an object declared `auto`: the type is the initializer's.
FoldedValue read_promoted(const Node& init, int depth, const EvalCtx& ctx) {
    if (too_deep(depth)) return {};
    const FoldedValue v = decayed(eval(init, depth + 1, outside(ctx)));
    return v.kind == FoldedValue::Int ? int_of(*ctx.ti, v.int_val, promoted_int_kind(v.ity, *ctx.ti)) : v;
}

// #2945 — a constexpr function's frame (EvalCtx::params): the slot a
// name denotes — the declaration it is pinned to, or (unpinned) the
// latest one spelled like it, a body's innermost declaration of the
// name. Null when the name is no parameter or local.
std::size_t frame_slot(const ConstexprFrame& frame, const Node& name) {
    if (name.kind != NodeKind::NameRef) return frame.size();
    for (std::size_t i = frame.size(); i-- > 0;) {
        const Node* decl = frame[i].first;
        const Declaration* rd = name.resolved_decl;
        const Node* const own = ast_helpers::child_at(*decl, decl->kind == NodeKind::Capture ? 0 : 1);
        if (rd ? rd->ast_node == decl : own && own->kind == NodeKind::NameRef && own->text == name.text) return i;
    }
    return frame.size();
}
const FoldedValue* frame_value(const ConstexprFrame& frame, const Node& name) {
    const std::size_t i = frame_slot(frame, name);
    return i < frame.size() ? &frame[i].second : nullptr;
}

// The variable, `this` or the call that the object `e` names is a part of. Null of what a pointer points to: a pointer has
// a value only where it points into a constant.
const Node* root_of_place(const Node& e) {
    const Node* root = &e;
    while (!root->children.empty() && root->children[0]) {
        const Node* const of = root->children[0].get();
        if ((root->kind == NodeKind::UnaryOp && root->punct_id == PunctuatorId::Star)
            || (root->kind == NodeKind::MemberAccess && root->punct_id == PunctuatorId::Arrow))
            return ast_helpers::peel_parens(of)->kind == NodeKind::ThisExpr ? ast_helpers::peel_parens(of) : nullptr;
        if (root->kind != NodeKind::MemberAccess && root->kind != NodeKind::SubscriptExpr && root->kind != NodeKind::ParenExpr) break;
        root = of;
    }
    return root;
}

// Does a reference in the frame name the variable in `slot`, or a part of it? Its value would not follow a change.
bool is_referred_to(const ConstexprFrame& frame, std::size_t slot) {
    return std::any_of(frame.begin() + static_cast<std::ptrdiff_t>(slot) + 1, frame.end(), [&](const auto& later) {
        const Node* const type = later.first->kind == NodeKind::VarDecl ? ast_helpers::child_at(*later.first, 0) : nullptr;
        const Node* const init = type && type_named(type)->kind == NodeKind::ReferenceType ? ast_helpers::child_at(*later.first, 2) : nullptr;
        const Node* const root = init ? root_of_place(*init) : nullptr;
        return root && frame_slot(frame, *root) == slot; });
}

// `v` as a slot of the frame holds it: converted to the declared type of the slot.
bool store_in_frame(std::pair<const Node*, FoldedValue>& slot, const FoldedValue& v, const target::TargetInfo& ti) {
    // Another name of the object may be read as well.
    const Node* type = slot.first->kind == NodeKind::Capture || slot.first->children.empty() ? nullptr
                                                                                            : type_named(slot.first->children[0].get());
    const bool temporary = slot.first->kind == NodeKind::ParamDecl && slot.second.of_a_temporary;
    if (temporary && type && type->kind == NodeKind::ReferenceType && !type->children.empty()) type = type_named(type->children[0].get());
    if (!type || type->kind == NodeKind::ReferenceType) return false;
    FoldedValue converted;
    if (ast_helpers::is_auto_builtin(*type)) {
        // The value of an `Int` has the promoted type: that of `auto c = 'a';` is not known here.
        const Node* const init = ast_helpers::child_at(*slot.first, 2);
        if (slot.second.kind != v.kind) return false;
        if (v.kind == FoldedValue::Int && slot.second.ity == IntKind::Int && !(init && init->kind == NodeKind::IntegerLit)) return false;
        if (v.kind == FoldedValue::Real) return false;
        converted = v.kind == FoldedValue::Int ? converted_to(ti, v, slot.second.ity) : v;
    } else {
        converted = held_as(*type, v, ti);
    }
    if (converted.kind == FoldedValue::None) return false;
    if (converted.kind == FoldedValue::Object) converted = object_value(copy_of(converted.held->object));
    slot.second = converted;
    slot.second.of_a_temporary = temporary;
    return true;
}

// The operator of a compound assignment, `=` for `=`, or nothing.
std::optional<PunctuatorId> operator_of_assignment(PunctuatorId op) {
    switch (op) {
        case PunctuatorId::Assign:           return PunctuatorId::Assign;
        case PunctuatorId::PlusAssign:       return PunctuatorId::Plus;
        case PunctuatorId::MinusAssign:      return PunctuatorId::Minus;
        case PunctuatorId::StarAssign:       return PunctuatorId::Star;
        case PunctuatorId::SlashAssign:      return PunctuatorId::Slash;
        case PunctuatorId::PercentAssign:    return PunctuatorId::Percent;
        case PunctuatorId::AmpAssign:        return PunctuatorId::Amp;
        case PunctuatorId::PipeAssign:       return PunctuatorId::Pipe;
        case PunctuatorId::CaretAssign:      return PunctuatorId::Caret;
        case PunctuatorId::LeftShiftAssign:  return PunctuatorId::LeftShift;
        case PunctuatorId::RightShiftAssign: return PunctuatorId::RightShift;
        default:                             return std::nullopt;
    }
}

bool is_increment(const Node& e) {
    return (e.kind == NodeKind::UnaryOp || e.kind == NodeKind::PostfixUnaryOp)
        && (e.punct_id == PunctuatorId::PlusPlus || e.punct_id == PunctuatorId::MinusMinus);
}

// Do the places `a` and `b`, names of constants, name one object for certain? A string literal is the one written there.
bool same_place(const Node& a, const Node& b) {
    if (a.kind != b.kind || a.punct_id != b.punct_id || a.text != b.text || a.int_value != b.int_value
        || a.resolved_decl != b.resolved_decl || a.children.size() != b.children.size()
        || (a.kind == NodeKind::StringLit && a.start_loc.offset != b.start_loc.offset)) return false;
    for (std::size_t i = 0; i < a.children.size(); ++i)
        if (!a.children[i] || !b.children[i] || !same_place(*a.children[i], *b.children[i])) return false;
    return true;
}

// `l op r`, where one operand is a pointer ([expr.add], [expr.rel], [expr.eq]).
FoldedValue pointer_operation(PunctuatorId op, FoldedValue l, FoldedValue r, int depth, const EvalCtx& ctx) {
    const target::TargetInfo& ti = *ctx.ti;
    const auto truth = [](bool b) { return FoldedValue{FoldedValue::Bool, 0, b}; };
    const bool equality = op == PunctuatorId::Equal || op == PunctuatorId::NotEqual;
    if (l.kind == FoldedValue::Address && r.kind == FoldedValue::Address) {
        const HeldValue &a = *l.held, &b = *r.held;
        const bool one = (a.object.init && a.object.init == b.object.init)
            || (a.designated && b.designated && same_place(*a.designated, *b.designated));
        if (one && a.index >= 0 && b.index >= 0) {
            switch (op) {
                case PunctuatorId::Minus:        return int_of(ti, a.index - b.index, ti.ptrdiff_type);
                case PunctuatorId::Equal:        return truth(a.index == b.index);
                case PunctuatorId::NotEqual:     return truth(a.index != b.index);
                case PunctuatorId::Less:         return truth(a.index < b.index);
                case PunctuatorId::LessEqual:    return truth(a.index <= b.index);
                case PunctuatorId::Greater:      return truth(a.index > b.index);
                case PunctuatorId::GreaterEqual: return truth(a.index >= b.index);
                default:                         return {};
            }
        }
        if (!equality) return {};
        if (is_null_address(l) || is_null_address(r))
            return truth((is_null_address(l) && is_null_address(r)) == (op == PunctuatorId::Equal));
        if (one && a.index < 0 && b.index < 0) return truth(op == PunctuatorId::Equal);
        const NodePtr x = a.designated ? literal_of(l, *a.designated, ti) : nullptr;
        const NodePtr y = b.designated ? literal_of(r, *b.designated, ti) : nullptr;
        const auto same = x && y ? canonical::equal_pointer_constants(*x, *y, ti) : std::nullopt;
        return same ? truth(*same == (op == PunctuatorId::Equal)) : FoldedValue{};
    }
    if (equality) {
        FoldedValue& number = l.kind == FoldedValue::Address ? r : l;
        if (number.kind != FoldedValue::Int || number.int_val != 0) return {};
        number = address_of(nullptr);
        return pointer_operation(op, l, r, depth, ctx);
    }
    if (op == PunctuatorId::Plus && r.kind == FoldedValue::Address) std::swap(l, r);
    if (l.kind != FoldedValue::Address || (op != PunctuatorId::Plus && op != PunctuatorId::Minus)) return {};
    const std::optional<std::int64_t> n = index_value(r);
    if (!n) return {};
    if (*n == 0) return l;
    const std::optional<std::int64_t> bound = l.held->index >= 0 && l.held->object.init ? array_bound(l.held->object, depth, ctx)
                                                                                         : std::nullopt;
    const std::int64_t at = op == PunctuatorId::Plus ? l.held->index + *n : l.held->index - *n;
    return bound && at >= 0 && at <= *bound ? address_of(l.held->designated, l.held->object, at) : FoldedValue{};
}

// `l op r` by the built-in operator.
FoldedValue built_in_operation(PunctuatorId op, const FoldedValue& l, const FoldedValue& r, int depth, const EvalCtx& ctx) {
    const auto pointer = [](const FoldedValue& v) {
        return v.kind == FoldedValue::Address || (v.kind == FoldedValue::Object && is_array(v.held->object)); };
    if (pointer(l) || pointer(r)) return pointer_operation(op, decayed(l), decayed(r), depth, ctx);
    if (l.kind == FoldedValue::Real || r.kind == FoldedValue::Real) return real_operation(op, l, r, *ctx.ti);
    Node shape;
    shape.kind = NodeKind::BinaryOp;
    shape.punct_id = op;
    return eval_binary(*ctx.ti, shape, l, r);
}

// `o` with a list of its own, one item for each member or element.
ConstantSubobject built_object(const ConstantSubobject& o, int depth, const EvalCtx& ctx) {
    if (!o.init || (o.built && o.init->kind == NodeKind::InitList)) return o;
    const EvalCtx fresh = outside(ctx);
    if (!is_array(o)) return aggregate_object(*o.type, *o.init, depth + 1, fresh);
    if (o.init->kind == NodeKind::InitList) return array_object(*o.type, *o.init, depth + 1, fresh);
    const std::optional<std::int64_t> bound = array_bound(o, depth, ctx);
    if (!bound || *bound > 4096) return {};
    auto list = std::make_shared<Node>();
    list->kind = NodeKind::InitList;
    for (std::int64_t i = 0; i < *bound; ++i) {
        const ConstantSubobject c = element_of(o, i, depth, ctx);
        if (!c.init) return {};
        list->children.push_back(literal_of(read_constant(*c.type, *c.init, depth, ctx), *o.type, *ctx.ti));
    }
    const Node* const init = list.get();
    return {o.type, init, std::move(list), o.made_type};
}

ConstantSubobject with_item(const ConstantSubobject& o, std::size_t at, NodePtr item) {
    std::shared_ptr<Node> list = deep_copy(*o.init);
    if (!item || at >= list->children.size()) return {};
    list->children[at] = std::move(item);
    const Node* const init = list.get();
    return {o.type, init, std::move(list), o.made_type};
}

// `object` after `object.name = v`.
ConstantSubobject with_member(ConstantSubobject object, std::string_view name, const FoldedValue& v, int depth, const EvalCtx& ctx) {
    object = object.complete ? ConstantSubobject{} : built_object(object, depth, ctx);
    const Declaration* const cls = object.init ? plain_class_of(object.type) : nullptr;
    if (!cls) return {};
    const auto fields = own_data_members(cls);
    const std::size_t bases = cls->bases.size();
    if (object.init->children.size() != bases + fields.size()) return {};
    for (std::size_t i = 0; i < fields.size(); ++i) {
        if (fields[i]->name != name) continue;
        const Node* const decl = fields[i]->ast_node;
        if (!decl || decl->kind == NodeKind::BitFieldDecl || decl->children.empty() || !decl->children[0]
            || type_named(decl->children[0].get())->kind == NodeKind::ReferenceType) return {};
        const FoldedValue held = held_as(*decl->children[0], v, *ctx.ti);
        return with_item(object, bases + i, literal_of(held, *decl, *ctx.ti));
    }
    for (std::size_t i = 0; i < bases; ++i) {
        const Node* const item = object.init->children[i].get();
        if (!item) return {};
        const auto type = std::make_shared<const Node>(name_of_class(*cls->bases[i], *object.type));
        const ConstantSubobject part = with_member({type.get(), item, object.built, type}, name, v, depth, ctx);
        if (part.init) return with_item(object, i, deep_copy(*part.init));
    }
    return {};
}

// `array` after `array[i] = v`.
ConstantSubobject with_element(ConstantSubobject array, std::int64_t i, const FoldedValue& v, int depth, const EvalCtx& ctx) {
    const std::optional<std::int64_t> bound = array_bound(array, depth, ctx);
    if (!bound || i < 0 || i >= *bound || *bound > 4096) return {};
    array = built_object(array, depth, ctx);
    if (!array.init) return {};
    const Node& elem = *type_named(array.type)->children[0];
    NodePtr item = literal_of(held_as(elem, v, *ctx.ti), *array.type, *ctx.ti);
    const std::size_t at = static_cast<std::size_t>(i);
    if (at >= array.init->children.size()) {
        if (!is_scalar_type(elem)) return {};
        std::shared_ptr<Node> list = deep_copy(*array.init);
        while (list->children.size() <= at) list->children.push_back(make_int_lit(*ctx.ti, 0, *array.type, IntKind::Int));
        const Node* const init = list.get();
        array = {array.type, init, std::move(list), array.made_type};
    }
    return with_item(array, at, std::move(item));
}

// `e = v`, where `e` is a variable of the function, `*this`, or a member or an element of such an object. A pointer or a
// reference is not followed.
bool store(const Node& e, const FoldedValue& v, ConstexprFrame& frame, int depth, const EvalCtx& ctx) {
    if (v.kind == FoldedValue::None || too_deep(depth)) return false;
    const Node& at = *ast_helpers::peel_parens(&e);
    const auto is_this = [](const Node& o) { return ast_helpers::peel_parens(&o)->kind == NodeKind::ThisExpr; };
    const auto store_in_this = [&](const ConstantSubobject& o) {
        FoldedValue changed = object_value(o);
        if (changed.kind == FoldedValue::None) return false;
        *ctx.self = std::move(changed);
        return true;
    };
    const Node* const first = at.children.empty() ? nullptr : at.children[0].get();
    switch (at.kind) {
        case NodeKind::NameRef:
            if (const std::size_t slot = frame_slot(frame, at); slot < frame.size())
                return !is_referred_to(frame, slot) && store_in_frame(frame[slot], v, *ctx.ti);
            return may_name_own_member(at, ctx) && store_in_this(with_member(*this_object(ctx), at.text, v, depth, ctx));
        case NodeKind::UnaryOp:
            return at.punct_id == PunctuatorId::Star && first && is_this(*first) && this_object(ctx) && v.kind == FoldedValue::Object
                && plain_class_of(v.held->object.type) == plain_class_of(this_object(ctx)->type) && store_in_this(v.held->object);
        case NodeKind::MemberAccess: {
            if (at.children.size() != 2 || !first || !at.children[1]) return false;
            if (at.punct_id == PunctuatorId::Arrow)
                return is_this(*first) && this_object(ctx)
                    && store_in_this(with_member(*this_object(ctx), at.children[1]->text, v, depth, ctx));
            const ConstantSubobject owner = constant_subobject(*first, depth + 1, ctx);
            return owner.init && store(*first, object_value(with_member(owner, at.children[1]->text, v, depth, ctx)), frame, depth + 1, ctx);
        }
        case NodeKind::SubscriptExpr: {
            if (at.children.size() != 2 || !first || !at.children[1]) return false;
            const FoldedValue array = eval(*first, depth + 1, ctx);
            const std::optional<std::int64_t> i = index_value(eval(*at.children[1], depth + 1, ctx));
            return i && array.kind == FoldedValue::Object && is_array(array.held->object)
                && store(*first, object_value(with_element(array.held->object, *i, v, depth, ctx)), frame, depth + 1, ctx);
        }
        default: return false;
    }
}

// `x.name(args)`: the call that an operator expression or `x(args)` stands for.
NodePtr member_call(const Node& x, std::string_view name, const std::vector<const Node*>& args) {
    const auto made = [&](NodeKind kind) {
        auto n = std::make_unique<Node>();
        n->kind = kind;
        n->start_loc = x.start_loc;
        n->end_loc = x.end_loc;
        n->tu_order = x.tu_order;
        return n;
    };
    NodePtr member = made(NodeKind::MemberAccess), text = made(NodeKind::NameRef), list = made(NodeKind::ArgList);
    text->text = name;
    member->punct_id = PunctuatorId::Dot;
    member->children.push_back(deep_copy(x));
    member->children.push_back(std::move(text));
    for (const Node* a : args) list->children.push_back(deep_copy(*a));
    NodePtr call = made(NodeKind::CallExpr);
    call->children.push_back(std::move(member));
    call->children.push_back(std::move(list));
    return call;
}

// Its value. What is known of `x` and of the arguments is known in the copy.
FoldedValue eval_member_call(const Node& x, std::string_view name, const std::vector<const Node*>& args, int depth, const EvalCtx& ctx) {
    const NodePtr call = member_call(x, name, args);
    std::vector<EvalCtx::Known> known;
    known.reserve(args.size() + 1);
    EvalCtx with = ctx;
    const auto note = [&](const Node& of, const Node& copy) {
        const FoldedValue* const v = known_value(of, ctx);
        if (!v) return;
        known.push_back({&copy, v, with.known});
        with.known = &known.back();
    };
    note(x, *call->children[0]->children[0]);
    for (std::size_t i = 0; i < args.size(); ++i) note(*args[i], *call->children[1]->children[i]);
    return eval(*call, depth + 1, with);
}

// The name of the operator function `op` of a class; a literal, as the names of nodes are views.
std::string_view assignment_operator_name(PunctuatorId op) {
    switch (op) {
        case PunctuatorId::Assign:           return "operator=";
        case PunctuatorId::PlusAssign:       return "operator+=";
        case PunctuatorId::MinusAssign:      return "operator-=";
        case PunctuatorId::StarAssign:       return "operator*=";
        case PunctuatorId::SlashAssign:      return "operator/=";
        case PunctuatorId::PercentAssign:    return "operator%=";
        case PunctuatorId::AmpAssign:        return "operator&=";
        case PunctuatorId::PipeAssign:       return "operator|=";
        case PunctuatorId::CaretAssign:      return "operator^=";
        case PunctuatorId::LeftShiftAssign:  return "operator<<=";
        case PunctuatorId::RightShiftAssign: return "operator>>=";
        case PunctuatorId::PlusPlus:         return "operator++";
        case PunctuatorId::MinusMinus:       return "operator--";
        default:                             return {};
    }
}

// Is `x = y` the copy of every member, by no function that the class declares?
bool copies_every_member(const Declaration* cls, int hop = 0) {
    const Scope* const members = cls && hop < 64 ? cls->introduced_scope : nullptr;
    if (!members) return false;
    if (const auto* const own = members->find_direct("operator="))
        for (const Declaration* f : *own) if (!f || !f->ast_node || !f->ast_node->is_defaulted) return false;
    if (!std::all_of(cls->bases.begin(), cls->bases.end(), [&](const Declaration* b) { return copies_every_member(b, hop + 1); })) return false;
    const auto fields = own_data_members(cls);
    return std::all_of(fields.begin(), fields.end(), [&](const Declaration* f) {
        const Node* t = f->ast_node && !f->ast_node->children.empty() ? type_named(f->ast_node->children[0].get()) : nullptr;
        while (t && t->kind == NodeKind::ArrayType && !t->children.empty()) t = type_named(t->children[0].get());
        return t && (is_scalar_type(*t) || copies_every_member(plain_class_of(t), hop + 1)); });
}

bool changes_an_object(const Node& e) {
    return is_increment(e) || (e.kind == NodeKind::BinaryOp && operator_of_assignment(e.punct_id))
        || std::any_of(e.children.begin(), e.children.end(), [](const NodePtr& c) { return c && changes_an_object(*c); });
}

bool run_for_effects(const Node& e, ConstexprFrame& frame, int depth, const EvalCtx& ctx);

// The value of `e`, which may assign to a slot of the frame or step it: by itself, in
// parentheses, or in an operand of `,`, `&&` or `||`. All else is a question for `eval`.
FoldedValue eval_with_effects(const Node& e, ConstexprFrame& frame, int depth, const EvalCtx& ctx,
                              bool condition = false) {
    if (e.kind == NodeKind::ParenExpr && e.children.size() == 1 && e.children[0])
        return eval_with_effects(*e.children[0], frame, depth, ctx, condition);
    const bool changes = changes_an_object(e);
    const auto as_condition = [&](const FoldedValue& v) {
        return condition && (v.kind == FoldedValue::Real || v.kind == FoldedValue::Address) ? as_bool(v) : v; };
    // The evaluation of a call, with what it does to the object it is called on.
    const auto call = [&](const Node& c, const EvalCtx& with) -> FoldedValue {
        EvalCtx::CallEffect effect{&c};
        EvalCtx once = with;
        once.effect = &effect;
        const FoldedValue v = eval(c, depth, once);
        if (!effect.changed || v.kind == FoldedValue::None) return v;
        const Node& callee = *ast_helpers::peel_parens(c.children[0].get());
        if (callee.kind == NodeKind::MemberAccess && callee.punct_id != PunctuatorId::Arrow)
            return store(*callee.children[0], effect.object, frame, depth, ctx) ? v : FoldedValue{};
        if (!this_object(ctx) || (callee.kind == NodeKind::MemberAccess
                                  && ast_helpers::peel_parens(callee.children[0].get())->kind != NodeKind::ThisExpr)) return {};
        *ctx.self = effect.object;
        return v;
    };
    if (!changes) {
        if (e.kind == NodeKind::CallExpr && e.children.size() == 2 && e.children[0]) return as_condition(call(e, ctx));
        return condition ? eval_condition(e, depth, ctx) : eval(e, depth, ctx);
    }
    if (e.children.empty() || !e.children[0]) return {};
    if (e.kind == NodeKind::CommaExpr) {
        if (e.resolved_decl) return {};
        for (std::size_t i = 0; i + 1 < e.children.size(); ++i)
            if (!e.children[i] || !run_for_effects(*e.children[i], frame, depth, ctx)) return {};
        return e.children.back() ? eval_with_effects(*e.children.back(), frame, depth, ctx, condition) : FoldedValue{};
    }
    const target::TargetInfo& ti = *ctx.ti;
    // The left operand without its effects, which it has first: `a[i++]`, itself an assignment in `(m += 1) += 2`.
    NodePtr settled;
    const auto place = [&]() -> const Node* {
        const Node* left = ast_helpers::peel_parens(e.children[0].get());
        while (left && changes_an_object(*left)) {
            const bool assigns = left->kind == NodeKind::BinaryOp && operator_of_assignment(left->punct_id);
            if (assigns || (left->kind == NodeKind::UnaryOp && is_increment(*left))) {
                if (eval_with_effects(*left, frame, depth, ctx).kind == FoldedValue::None) return nullptr;
                left = ast_helpers::peel_parens(left->children[0].get());
                if (changes_an_object(*left)) return nullptr;
                break;
            }
            if (left->kind != NodeKind::SubscriptExpr || left->children.size() != 2 || !left->children[0] || !left->children[1]
                || changes_an_object(*left->children[0])) return nullptr;
            const std::optional<std::int64_t> i = index_value(eval_with_effects(*left->children[1], frame, depth, ctx));
            if (!i || *i < 0) return nullptr;
            settled = subscript_of(*left->children[0], *i, ti);
            left = settled.get();
        }
        return left;
    };
    const auto arithmetic = [&](PunctuatorId op, const FoldedValue& l, const FoldedValue& r) {
        const auto promoted = [&](const FoldedValue& v) {   // `b |= x > 1`
            return v.kind == FoldedValue::Bool ? int_of(ti, v.bool_val, IntKind::Int) : v; };
        return built_in_operation(op, promoted(l), promoted(r), depth, ctx);
    };
    const auto of_class = [](const FoldedValue& v) { return v.kind == FoldedValue::Object && !is_array(v.held->object); };
    if (is_increment(e)) {
        const Node* const at = place();
        const FoldedValue before = at && e.children.size() == 1 ? eval(*at, depth, ctx) : FoldedValue{};
        const bool postfix = e.kind == NodeKind::PostfixUnaryOp;
        if (of_class(before)) {
            const NodePtr c = member_call(*at, assignment_operator_name(e.punct_id),
                                          postfix ? std::vector<const Node*>{&zero_literal()} : std::vector<const Node*>{});
            return call(*c, ctx);
        }
        if (e.resolved_decl || (before.kind != FoldedValue::Int && before.kind != FoldedValue::Address && before.kind != FoldedValue::Real))
            return {};
        const PunctuatorId op = e.punct_id == PunctuatorId::PlusPlus ? PunctuatorId::Plus : PunctuatorId::Minus;
        if (!store(*at, arithmetic(op, before, int_of(ti, 1, IntKind::Int)), frame, depth, ctx)) return {};
        return as_condition(postfix ? before : eval(*at, depth, ctx));
    }
    if (e.kind == NodeKind::BinaryOp && !e.resolved_decl && e.children.size() == 2 && e.children[1]
        && (e.punct_id == PunctuatorId::LogicalAnd || e.punct_id == PunctuatorId::LogicalOr)) {
        FoldedValue v;
        for (const NodePtr& operand : e.children) {
            v = as_bool(eval_with_effects(*operand, frame, depth, ctx, true));
            if (v.kind != FoldedValue::Bool) return {};
            if (v.bool_val == (e.punct_id == PunctuatorId::LogicalOr)) break;
        }
        return v;
    }
    if (e.kind == NodeKind::TernaryExpr && e.children.size() == 3) {
        const FoldedValue c = as_bool(eval_with_effects(*e.children[0], frame, depth, ctx, true));
        const NodePtr& arm = e.children[c.bool_val ? 1 : 2];
        return c.kind == FoldedValue::Bool && arm ? eval_with_effects(*arm, frame, depth, ctx, condition) : FoldedValue{};
    }
    const std::optional<PunctuatorId> op = e.kind == NodeKind::BinaryOp ? operator_of_assignment(e.punct_id) : std::nullopt;
    if (op) {
        if (e.children.size() != 2 || !e.children[1]) return {};
        // Before the left one ([expr.assign]/1).
        FoldedValue v = e.children[1]->kind == NodeKind::InitList ? FoldedValue{} : eval_with_effects(*e.children[1], frame, depth, ctx);
        const Node* const at = v.kind != FoldedValue::None ? place() : nullptr;
        if (!at) return {};
        const FoldedValue before = *op != PunctuatorId::Assign || v.kind == FoldedValue::Object ? eval(*at, depth, ctx) : FoldedValue{};
        if (of_class(before)
            && !(*op == PunctuatorId::Assign && of_class(v) && copies_every_member(plain_class_of(before.held->object.type))
                 && plain_class_of(v.held->object.type) == plain_class_of(before.held->object.type))) {
            const NodePtr c = member_call(*at, assignment_operator_name(e.punct_id), {e.children[1].get()});
            EvalCtx with = ctx;
            const EvalCtx::Known known{c->children[1]->children[0].get(), &v, ctx.known};
            with.known = &known;
            return call(*c, with);
        }
        if (e.resolved_decl && !of_class(before)) return {};   // an operator function
        if (*op != PunctuatorId::Assign) v = arithmetic(*op, before, v);
        return store(*at, v, frame, depth, ctx) ? as_condition(eval(*at, depth, ctx)) : FoldedValue{};
    }
    // Any other expression: the operands with their effects, and then `e` over their values.
    if (e.kind != NodeKind::BinaryOp && e.kind != NodeKind::UnaryOp && e.kind != NodeKind::SubscriptExpr && e.kind != NodeKind::CallExpr
        && e.kind != NodeKind::CastExpr && e.kind != NodeKind::NamedCast && e.kind != NodeKind::MemberAccess) return {};
    const bool is_call = e.kind == NodeKind::CallExpr;
    if (is_call && (e.children.size() != 2 || !e.children[1] || changes_an_object(*e.children[0]))) return {};
    const bool is_cast = e.kind == NodeKind::CastExpr || e.kind == NodeKind::NamedCast;
    const auto& operands = is_call ? e.children[1]->children : e.children;
    std::vector<FoldedValue> values(operands.size());
    std::vector<EvalCtx::Known> known(operands.size());
    EvalCtx with = ctx;
    for (std::size_t i = is_cast ? 1 : 0; i < operands.size(); ++i) {
        if (!operands[i]) return {};
        if (e.kind == NodeKind::MemberAccess && i > 0) break;
        values[i] = eval_with_effects(*operands[i], frame, depth, ctx);
        if (values[i].kind == FoldedValue::None && changes_an_object(*operands[i])) return {};
        known[i] = {operands[i].get(), &values[i], with.known};
        if (values[i].kind != FoldedValue::None) with.known = &known[i];
    }
    if (is_call) return as_condition(call(e, with));
    return condition ? eval_condition(e, depth, with) : eval(e, depth, with);
}

// `e` without its value: a statement, a left operand of `,`, what is behind `(void)`.
bool run_for_effects(const Node& e, ConstexprFrame& frame, int depth, const EvalCtx& ctx) {
    if (e.kind == NodeKind::StringLit) return true;   // `static_cast<void>("text")`
    if (e.children.empty() || !e.children[0]) return eval(e, depth, ctx).kind != FoldedValue::None;
    if (e.kind == NodeKind::ParenExpr) return run_for_effects(*e.children[0], frame, depth, ctx);
    if (e.kind == NodeKind::CommaExpr)
        return std::all_of(e.children.begin(), e.children.end(), [&](const NodePtr& c) {
            return c && run_for_effects(*c, frame, depth, ctx); });
    if ((e.kind == NodeKind::CastExpr || e.kind == NodeKind::NamedCast) && e.children.size() == 2 && e.children[1]
        && e.children[0]->kind == NodeKind::BuiltinType && e.children[0]->keyword_id == KeywordId::Void)
        return run_for_effects(*e.children[1], frame, depth, ctx);
    if (e.kind == NodeKind::CallExpr && e.children.size() == 2 && e.children[1]   // `void(0)`, `void()`
        && e.children[0]->kind == NodeKind::BuiltinType && e.children[0]->keyword_id == KeywordId::Void)
        return e.children[1]->children.empty()
            || (e.children[1]->children.size() == 1 && e.children[1]->children[0]
                && run_for_effects(*e.children[1]->children[0], frame, depth, ctx));
    if (e.kind == NodeKind::TernaryExpr && e.children.size() == 3) {
        const FoldedValue c = eval_with_effects(*e.children[0], frame, depth, ctx, true);
        if (c.kind != FoldedValue::Bool && c.kind != FoldedValue::Int) return false;
        const NodePtr& arm = e.children[(c.kind == FoldedValue::Bool ? c.bool_val : c.int_val != 0) ? 1 : 2];
        return arm && run_for_effects(*arm, frame, depth, ctx);
    }
    return eval_with_effects(e, frame, depth, ctx).kind != FoldedValue::None;
}

// The object of the type `type` that `T x;` makes; an array of scalars has elements without values.
ConstantSubobject default_initialized(const Node& type, int depth, const EvalCtx& ctx) {
    const Node* const named = type_named(&type);
    static const Node nothing = [] {
        Node n;
        n.kind = NodeKind::ArgList;
        return n;
    }();
    if (!named) return {};
    if (named->kind != NodeKind::ArrayType) return object_of(type, nothing, depth + 1, ctx);
    if (named->children.size() < 2 || !named->children[0] || !named->children[1]) return {};
    const Node& elem = *named->children[0];
    const FoldedValue bound = eval(*named->children[1], depth + 1, outside(ctx));
    if (bound.kind != FoldedValue::Int || bound.int_val < 0 || bound.int_val > 4096) return {};
    auto list = std::make_shared<Node>();
    list->kind = NodeKind::InitList;
    const ConstantSubobject one = is_scalar_type(elem) || !bound.int_val ? ConstantSubobject{} : default_initialized(elem, depth + 1, ctx);
    for (std::int64_t i = 0; i < bound.int_val; ++i) list->children.push_back(one.init ? deep_copy(*one.init) : nullptr);
    const Node* const init = list.get();
    return {&type, init, std::move(list)};
}

// The value of `return e;`, converted to the return type.
FoldedValue returned_value(const Node& e, ConstexprFrame& frame, int depth, const EvalCtx& ctx) {
    if (e.kind == NodeKind::InitList) return ctx.returns ? initialized(*ctx.returns, e, depth, ctx) : FoldedValue{};
    FoldedValue v = eval_with_effects(e, frame, depth, ctx);
    if (v.kind == FoldedValue::Object && !(ctx.returns && type_named(ctx.returns)->kind == NodeKind::ReferenceType)) {
        if (!taken_as_it_is(e, v)) return {};
        if (!is_array(v.held->object)) v = object_value(copy_of(v.held->object));
    }
    if (!ctx.returns || v.kind == FoldedValue::None) return v;
    const FoldedValue as_declared = held_as(*ctx.returns, v, *ctx.ti);
    if (as_declared.kind != FoldedValue::None || is_scalar_type(*ctx.returns)) return as_declared;
    const EvalCtx::Known known{&e, &v, ctx.known};
    EvalCtx with = ctx;
    with.known = &known;
    return initialized(*ctx.returns, e, depth, with);   // a constructor converts it
}

// The `for` of a block that `desugar_range_for` wrote, `{ auto& __range = r; auto __it = …; auto __end = …; for (…) … }`, or null.
const Node* range_for_loop(const Node& block) {
    const Node* const range = block.children.size() == 4 ? block.children[0].get() : nullptr;
    const Node* const name = range && range->kind == NodeKind::VarDecl ? ast_helpers::child_at(*range, 1) : nullptr;
    const Node* const loop = name && name->text.substr(0, 8) == "__range_" ? block.children[3].get() : nullptr;
    const Node* const body = loop && loop->kind == NodeKind::ForStmt ? ast_helpers::child_at(*loop, 3) : nullptr;
    const Node* const element = body ? ast_helpers::child_at(*body, 0) : nullptr;
    return element && element->kind == NodeKind::VarDecl && element->children.size() == 3 && element->children[2] ? loop : nullptr;
}

// That loop over the array `range`: `*__it` is each element, as no pointer has a value that points to a variable.
StmtResult exec_over_array(const FoldedValue& range, const Node& loop, ConstexprFrame& frame, int depth, const EvalCtx& ctx,
                           FoldedValue& ret, int& budget) {
    const ConstantSubobject& array = range.held->object;
    const std::optional<std::int64_t> bound = array_bound(array, depth, ctx);
    if (!bound) return StmtResult::Unknown;
    EvalCtx with = ctx;
    if (ctx.call_scope)
        for (Scope* own : ctx.call_scope->children) if (own && own->ast_node == &loop) with.call_scope = own;
    const Node& body = *loop.children[3];
    for (std::int64_t i = 0; i < *bound; ++i) {
        const ConstantSubobject o = element_of(array, i, depth, ctx);
        if (--budget < 0 || !o.init) return StmtResult::Unknown;
        const std::shared_ptr<const Node> at = range.held->designated ? subscript_of(*range.held->designated, i, *ctx.ti) : nullptr;
        const FoldedValue element = is_scalar_type(*o.type) ? read_constant(*o.type, *o.init, depth, ctx) : object_value(o, at);
        const EvalCtx::Known known{body.children[0]->children[2].get(), &element, ctx.known};
        with.known = &known;
        const std::size_t mark = frame.size();
        const StmtResult r = exec_constexpr_stmt(body, frame, depth, with, ret, budget);
        frame.resize(mark);
        if (r == StmtResult::Returned || r == StmtResult::Unknown) return r;
        if (r == StmtResult::Break) break;
    }
    return StmtResult::Next;
}

// #2945 — the statements of a constexpr function body ([dcl.constexpr]/3,
// [expr.const]/5) a noexcept condition calls, run over its frame: a
// declaration of a builtin integral / bool local with an initializer,
// an expression with its effects on the frame (`run_for_effects`), `if` / `else`, nested blocks,
// `for` / `while` / `do` with `break` / `continue` ([stmt.iter],
// [stmt.jump]) and `return`. Anything else — a call for its side
// effect, a class local, a declaration as a condition — leaves the call
// unknown, as does running out of `budget` (every statement and every
// iteration spends one).
// A `case` or `default` of the switch around `n`, somewhere in `n`?
bool holds_a_label(const Node& n) {
    return n.kind == NodeKind::CaseLabel || n.kind == NodeKind::DefaultLabel
        || (n.kind != NodeKind::SwitchStmt && n.kind != NodeKind::LambdaExpr
            && std::any_of(n.children.begin(), n.children.end(), [](const NodePtr& c) { return c && holds_a_label(*c); }));
}

// `bare_effect` runs `s`, an expression, as its expression statement (a
// `for` step).
StmtResult exec_constexpr_stmt(const Node& s, ConstexprFrame& frame, int depth,
                               const EvalCtx& ctx, FoldedValue& ret, int& budget,
                               const Node* bare_effect) {
    const target::TargetInfo& ti = *ctx.ti;
    if (--budget < 0) return StmtResult::Unknown;
    if (ctx.call_scope && !bare_effect) {
        // A statement with a scope of its own: a call in it stands there.
        for (Scope* own : ctx.call_scope->children) {
            if (!own || own->ast_node != &s) continue;
            EvalCtx inner = ctx;
            inner.call_scope = own;
            ++budget;
            return exec_constexpr_stmt(s, frame, depth, inner, ret, budget);
        }
    }
    switch (bare_effect ? NodeKind::ExprStmt : s.kind) {
        case NodeKind::Block: {
            const std::size_t mark = frame.size();
            StmtResult r = StmtResult::Next;
            if (const Node* const loop = range_for_loop(s)) {
                r = exec_constexpr_stmt(*s.children[0], frame, depth, ctx, ret, budget);
                const FoldedValue range = r == StmtResult::Next ? frame.back().second : FoldedValue{};
                if (range.kind == FoldedValue::Object && is_array(range.held->object)) {
                    r = exec_over_array(range, *loop, frame, depth, ctx, ret, budget);
                    frame.resize(mark);
                    return r;
                }
                frame.resize(mark);
                if (r != StmtResult::Next) return r;
            }
            for (const auto& c : s.children) {
                if (!c) continue;
                r = exec_constexpr_stmt(*c, frame, depth, ctx, ret, budget);
                if (r != StmtResult::Next) break;
            }
            frame.resize(mark);
            return r;
        }
        case NodeKind::DeclModifierList: {
            // `const int n = 4;` / `constexpr int n = 4;`
            const Node* var = nullptr;
            for (const auto& c : s.children) {
                if (!c) continue;
                if (c->kind == NodeKind::VarDecl && !var) { var = c.get(); continue; }
                if (c->kind == NodeKind::TokenKw && (c->keyword_id == KeywordId::Constexpr
                                                     || c->keyword_id == KeywordId::Const)) continue;
                return StmtResult::Unknown;
            }
            return var ? exec_constexpr_stmt(*var, frame, depth, ctx, ret, budget)
                       : StmtResult::Unknown;
        }
        case NodeKind::VarDecl: {
            if (s.children.size() < 2 || s.children.size() > 3 || !s.children[0] || !s.children[1]
                || s.children[1]->kind != NodeKind::NameRef) return StmtResult::Unknown;
            const Node& type = *s.children[0];
            const Node* const named = type_named(&type);
            const Node* const init = s.children.size() == 3 ? s.children[2].get() : nullptr;
            if (!named) return StmtResult::Unknown;
            const auto declare = [&](FoldedValue v) {
                frame.emplace_back(&s, std::move(v));
                return StmtResult::Next;
            };
            if (named->kind == NodeKind::ReferenceType) {
                // (A store to the variable that it names is refused while the reference is there: `is_referred_to`.)
                const Node* const root = init ? root_of_place(*init) : nullptr;
                const auto names_a_slot = [&](auto& self, const Node& e) -> bool {
                    return e.kind == NodeKind::ThisExpr || frame_slot(frame, e) < frame.size()
                        || std::any_of(e.children.begin(), e.children.end(), [&](const NodePtr& c) { return c && self(self, *c); }); };
                if (!init || (root && (root->kind == NodeKind::ThisExpr || (root->kind == NodeKind::CallExpr && names_a_slot(names_a_slot, *root))
                                       || (frame_slot(frame, *root) == frame.size() && may_name_own_member(*root, ctx))))) return StmtResult::Unknown;
                if (!named->children.empty() && named->children[0] && ast_helpers::is_auto_builtin(*type_named(named->children[0].get()))) {
                    const FoldedValue v = eval(*init, depth, ctx);   // `auto& x = y;`
                    return v.kind == FoldedValue::None ? StmtResult::Unknown : declare(v);
                }
                const FoldedValue v = initialized(type, *init, depth, ctx);
                return v.kind == FoldedValue::None ? StmtResult::Unknown : declare(v);
            }
            if (!init) {   // `int n;`: a slot without a value, which an assignment can give it
                if (is_scalar_type(type) && !ast_helpers::is_auto_builtin(*named)) return declare({});
                const ConstantSubobject o = default_initialized(type, depth, ctx);
                return o.init ? declare(object_value(o)) : StmtResult::Unknown;
            }
            if (!is_scalar_type(type) || ast_helpers::is_auto_builtin(*named)) {
                FoldedValue v;
                if (init->kind == NodeKind::CallExpr || changes_an_object(*init)) {
                    const FoldedValue given = eval_with_effects(*init, frame, depth, ctx);
                    const EvalCtx::Known known{init, &given, ctx.known};
                    EvalCtx with = ctx;
                    with.known = &known;
                    v = given.kind == FoldedValue::None ? given : initialized(type, *init, depth, with);
                } else {
                    v = initialized(type, *init, depth, ctx);
                }
                if (v.kind == FoldedValue::None) return StmtResult::Unknown;
                return declare(ast_helpers::is_auto_builtin(*named) && v.kind == FoldedValue::Real ? real_rounded(v, ti) : v);
            }
            const Node* value = init;
            while (value->kind == NodeKind::InitList && value->children.size() == 1 && value->children[0])   // `int n{4};`
                value = value->children[0].get();
            if (value->kind == NodeKind::InitList && !value->children.empty()) return StmtResult::Unknown;
            const FoldedValue v = held_as(type, value->kind == NodeKind::InitList ? int_of(ti, 0, IntKind::Int)
                                                                                 : eval_with_effects(*value, frame, depth, ctx), ti);
            return v.kind == FoldedValue::None ? StmtResult::Unknown : declare(v);
        }
        case NodeKind::EmptyStmt:
        case NodeKind::UsingAliasDecl:
        case NodeKind::StaticAssertDecl:
            return StmtResult::Next;
        case NodeKind::BreakStmt:
            return s.children.empty() ? StmtResult::Break : StmtResult::Unknown;
        case NodeKind::ContinueStmt:
            return s.children.empty() ? StmtResult::Continue : StmtResult::Unknown;
        case NodeKind::WhileStmt:
        case NodeKind::DoStmt:
        case NodeKind::ForStmt: {
            // while (cond) body / do body while (cond) /
            // for (init; cond; step) body — `cond` an expression (an
            // ExprStmt in a `for`, EmptyStmt when omitted), `step` a
            // bare expression or EmptyStmt.
            const bool is_for = s.kind == NodeKind::ForStmt;
            if (s.children.size() != (is_for ? 4u : 2u)) return StmtResult::Unknown;
            for (const auto& c : s.children) {
                if (!c) return StmtResult::Unknown;
            }
            const Node* cond = s.children[s.kind == NodeKind::WhileStmt ? 0 : 1].get();
            const Node& body = *(s.kind == NodeKind::WhileStmt ? s.children[1]
                                 : s.kind == NodeKind::DoStmt  ? s.children[0]
                                                               : s.children[3]);
            if (is_for) {
                if (cond->kind == NodeKind::EmptyStmt) {
                    cond = nullptr;
                } else if (cond->kind == NodeKind::ExprStmt && cond->children.size() == 1
                           && cond->children[0]) {
                    cond = cond->children[0].get();
                }   // (that of a range-based `for` is no statement)
            }
            if (cond && (cond->kind == NodeKind::VarDecl
                         || cond->kind == NodeKind::DeclModifierList)) {
                return StmtResult::Unknown;
            }
            const std::size_t mark = frame.size();
            auto leave = [&](StmtResult r) {
                frame.resize(mark);
                return r;
            };
            if (is_for) {
                // `int i = 0, j = n` is a block of two declarations, whose names are those of the loop.
                const Node& init = *s.children[0];
                const bool several = init.kind == NodeKind::Block;
                for (std::size_t i = 0; i < (several ? init.children.size() : 1); ++i) {
                    const Node* const one = several ? init.children[i].get() : &init;
                    if (!one || exec_constexpr_stmt(*one, frame, depth, ctx, ret, budget) != StmtResult::Next)
                        return leave(StmtResult::Unknown);
                }
            }
            bool first = true;
            for (;;) {
                if (--budget < 0) return leave(StmtResult::Unknown);
                if (cond && !(first && s.kind == NodeKind::DoStmt)) {
                    const FoldedValue c = eval_with_effects(*cond, frame, depth, ctx, true);
                    bool go = false;
                    if (c.kind == FoldedValue::Bool)      go = c.bool_val;
                    else if (c.kind == FoldedValue::Int)  go = c.int_val != 0;
                    else                                  return leave(StmtResult::Unknown);
                    if (!go) break;
                }
                first = false;
                const std::size_t body_mark = frame.size();
                const StmtResult r = exec_constexpr_stmt(body, frame, depth, ctx, ret, budget);
                frame.resize(body_mark);
                if (r == StmtResult::Returned || r == StmtResult::Unknown) return leave(r);
                if (r == StmtResult::Break) break;
                if (is_for && s.children[2]->kind != NodeKind::EmptyStmt) {
                    // The step is a bare expression, run as its statement.
                    const Node& step = *s.children[2];
                    if (exec_constexpr_stmt(step, frame, depth, ctx, ret, budget, &step)
                        != StmtResult::Next) return leave(StmtResult::Unknown);
                }
            }
            return leave(StmtResult::Next);
        }
        case NodeKind::ExprStmt: {
            if (!bare_effect && (s.children.size() != 1 || !s.children[0])) {
                return StmtResult::Unknown;
            }
            return run_for_effects(bare_effect ? *bare_effect : *s.children[0], frame, depth, ctx)
                ? StmtResult::Next : StmtResult::Unknown;
        }
        case NodeKind::IfStmt: {
            if (s.children.size() < 2 || s.children.size() > 3 || !s.children[0]
                || !s.children[1] || s.children[0]->kind == NodeKind::VarDecl
                || s.children[0]->kind == NodeKind::ExprStmt) return StmtResult::Unknown;
            const FoldedValue c = eval_with_effects(*s.children[0], frame, depth, ctx, true);
            bool taken = false;
            // `if consteval` holds its run-time answer as a literal; this is
            // a constant evaluation ([stmt.if]/3).
            if (s.keyword_id == KeywordId::Consteval) taken = !c.bool_val;
            else if (c.kind == FoldedValue::Bool) taken = c.bool_val;
            else if (c.kind == FoldedValue::Int)  taken = c.int_val != 0;
            else                                  return StmtResult::Unknown;
            const Node* branch = taken ? s.children[1].get()
                : (s.children.size() == 3 ? s.children[2].get() : nullptr);
            if (!branch) return StmtResult::Next;
            const std::size_t mark = frame.size();
            const StmtResult r = exec_constexpr_stmt(*branch, frame, depth, ctx, ret, budget);
            frame.resize(mark);
            return r;
        }
        case NodeKind::SwitchStmt: {
            // (init; cond) body: the labels stand between the statements of the body.
            const std::size_t at = s.children.size() - 2;
            if (s.children.size() < 2 || at > 1 || !s.children[0] || !s.children[at] || !s.children[at + 1]
                || s.children[at + 1]->kind != NodeKind::Block || s.children[at]->kind == NodeKind::VarDecl
                || s.children[at]->kind == NodeKind::DeclModifierList) return StmtResult::Unknown;
            const Node& body = *s.children[at + 1];
            const std::size_t mark = frame.size();
            const auto leave = [&](StmtResult r) {
                frame.resize(mark);
                return r;
            };
            if (at == 1 && exec_constexpr_stmt(*s.children[0], frame, depth, ctx, ret, budget) != StmtResult::Next)
                return leave(StmtResult::Unknown);
            const auto number = [](const FoldedValue& v) {
                return v.kind == FoldedValue::Bool ? std::optional<std::int64_t>(v.bool_val)
                    : v.kind == FoldedValue::Int ? std::optional<std::int64_t>(v.int_val) : std::nullopt; };
            const std::optional<std::int64_t> wanted = number(eval_with_effects(*s.children[at], frame, depth, ctx));
            if (!wanted) return leave(StmtResult::Unknown);
            EvalCtx inner = ctx;
            if (ctx.call_scope)
                for (Scope* own : ctx.call_scope->children) if (own && own->ast_node == &body) inner.call_scope = own;
            std::size_t from = body.children.size();
            bool found = false;
            for (std::size_t i = 0; i < body.children.size(); ++i) {
                const Node* const c = body.children[i].get();
                if (!c) continue;
                if (c->kind == NodeKind::DefaultLabel && !found) from = i;
                if (c->kind != NodeKind::CaseLabel) {
                    if (c->kind != NodeKind::DefaultLabel && holds_a_label(*c)) return leave(StmtResult::Unknown);
                    continue;
                }
                if (found) continue;
                const std::optional<std::int64_t> low = c->children.empty() || !c->children[0]
                    ? std::nullopt : number(eval(*c->children[0], depth, inner));
                const std::optional<std::int64_t> high = c->children.size() == 2 && c->children[1]
                    ? number(eval(*c->children[1], depth, inner)) : low;
                if (!low || !high) return leave(StmtResult::Unknown);
                found = c->children.size() == 2 ? *low <= *wanted && *wanted <= *high : *low == *wanted;
                if (found) from = i;
            }
            for (std::size_t i = from; i < body.children.size(); ++i) {
                const Node* const c = body.children[i].get();
                if (!c || c->kind == NodeKind::CaseLabel || c->kind == NodeKind::DefaultLabel) continue;
                const StmtResult r = exec_constexpr_stmt(*c, frame, depth, inner, ret, budget);
                if (r == StmtResult::Break) break;
                if (r != StmtResult::Next) return leave(r);
            }
            return leave(StmtResult::Next);
        }
        case NodeKind::ReturnStmt: {
            if (s.children.empty()) {   // of a `void` function, whose call has no value to read
                ret = int_of(ti, 0, IntKind::Int);
                return StmtResult::Returned;
            }
            if (s.children.size() != 1 || !s.children[0]) return StmtResult::Unknown;
            ret = returned_value(*s.children[0], frame, depth, ctx);
            return ret.kind == FoldedValue::None ? StmtResult::Unknown : StmtResult::Returned;
        }
        default:
            return StmtResult::Unknown;
    }
}

// Is `e` the name of an object, or `C{…}` of constants? What does not read the object is constant then.
bool names_or_makes_an_object(const Node& e, int depth, const EvalCtx& ctx) {
    const Node& o = *ast_helpers::peel_parens(&e);
    if (o.kind == NodeKind::NameRef || o.kind == NodeKind::QualifiedName) {
        const Declaration* d = o.resolved_decl;
        if (!d && !o.children.empty() && o.children.back()) d = o.children.back()->resolved_decl;
        return d ? d->kind == DeclKind::Variable : o.kind == NodeKind::NameRef;   // not bound yet in an instance
    }
    if (o.kind != NodeKind::CallExpr || o.children.size() != 2 || !o.children[0] || !o.children[1]) return false;
    const Declaration* const cls = o.children[0]->kind == NodeKind::TemplateId && !o.children[0]->children.empty()
            && o.children[0]->children[0]
        ? o.children[0]->children[0]->resolved_decl : plain_class_of(o.children[0].get());
    return cls && cls->kind == DeclKind::Type
        && std::all_of(o.children[1]->children.begin(), o.children[1]->children.end(), [&](const NodePtr& a) {
               return a && eval(*a, depth + 1, ctx).kind != FoldedValue::None; });
}

// The type of the complete object that `e` names or makes: a reference leads to what it is
// bound to. Null where that is not known.
const Node* type_of_complete_object(const Node& e, int depth) {
    const Node& o = *ast_helpers::peel_parens(&e);
    if (depth > kMaxNameFoldDepth) return nullptr;
    if (o.kind == NodeKind::CallExpr) return o.children.empty() ? nullptr : o.children[0].get();
    if (o.kind != NodeKind::NameRef && o.kind != NodeKind::QualifiedName) return nullptr;
    const Declaration* d = o.resolved_decl;
    if (!d && !o.children.empty() && o.children.back()) d = o.children.back()->resolved_decl;
    if (!d || d->kind != DeclKind::Variable || !d->ast_node || d->ast_node->kind != NodeKind::VarDecl
        || d->ast_node->children.empty()) return nullptr;
    const auto& parts = d->ast_node->children;
    const Node* const type = through_pinned_aliases(parts[0].get());
    if (!type || type->kind != NodeKind::ReferenceType) return type;
    return d->is_constexpr && parts.size() >= 3 && parts[2] ? type_of_complete_object(*parts[2], depth + 1) : nullptr;
}

// The class `type`, of which `member` was found: an instance of a class template is known by its own members.
const Declaration* class_of_object(const Node* type, const Declaration& member) {
    if (const Declaration* const cls = type ? plain_class_of(type) : nullptr) return cls;
    const Node* const id = type ? through_pinned_aliases(ast_helpers::peel_cv(type)) : nullptr;
    const Declaration* const owner = member.owning_scope ? member.owning_scope->owning_decl : nullptr;
    if (!id || !owner || id->kind != NodeKind::TemplateId || id->children.empty() || !id->children[0]) return nullptr;
    const std::string_view head = id->children[0]->text;
    return !head.empty() && owner->name.substr(0, head.size()) == head
            && (owner->name.size() == head.size() || owner->name[head.size()] == '<') ? owner : nullptr;
}

const Scope* members_of(const Declaration& cls) {
    const Scope* const s = cls.introduced_scope;
    const Scope* const body = s && s->kind != ScopeKind::Class ? scope_pred::class_body_of_template_params(s) : nullptr;
    return body ? body : s;
}

// Is the member function `d` virtual, by its own word or by that of a base ([class.virtual]/2)?
// True also where a base has a virtual function of that name with other parameters.
bool may_be_virtual(const Declaration& d, int depth = 0) {
    if (d.is_virtual || d.is_override || d.is_final_member) return true;
    const Scope* const s = d.owning_scope;
    if (!s || s->kind != ScopeKind::Class || !s->owning_decl || depth > kMaxNameFoldDepth) return false;
    for (const Declaration* base : s->owning_decl->bases) {
        const Scope* const members = base ? members_of(*base) : nullptr;
        const auto* const named = members ? members->find_direct(d.name) : nullptr;
        if (named && std::any_of(named->begin(), named->end(), [&](const Declaration* f) {
                return f && f->kind == DeclKind::Function && may_be_virtual(*f, depth + 1); })) return true;
    }
    return false;
}

// The function that a call of the virtual function `d` calls for a complete object of the class
// `cls` ([class.virtual]/2). Null where that is not known here.
const Declaration* final_overrider(const Declaration& d, const Declaration* cls) {
    for (int hop = 0; cls && hop < kMaxNameFoldDepth; ++hop) {
        const Scope* const members = members_of(*cls);
        if (!members) return nullptr;
        if (members == d.owning_scope) return &d;
        if (const auto* const named = members->find_direct(d.name)) {
            const Declaration* const f = named->size() == 1 ? named->front() : nullptr;
            if (!f || f->kind != DeclKind::Function || !f->ast_node || !d.ast_node) return nullptr;
            const auto parameters = [](const Declaration& of) {
                for (const auto& c : of.ast_node->children)
                    if (c && c->kind == NodeKind::ParamList) return static_cast<int>(c->children.size());
                return -1;
            };
            const bool overrides = f->is_override || f->is_final_member
                || (parameters(*f) == 0 && f->is_const_method == d.is_const_method);
            return overrides && parameters(*f) == parameters(d) ? f : nullptr;
        }
        if (cls->bases.size() != 1) return nullptr;
        cls = cls->bases[0];
    }
    return nullptr;
}

// The variable `l` of the call `l(41)`; once resolved, the name stands for the call operator.
const Declaration* variable_of_called_closure(const Node& callee) {
    const Declaration* const d = callee.kind == NodeKind::NameRef ? callee.resolved_decl : nullptr;
    if (!d || d->kind == DeclKind::Variable) return d;
    const Scope* const closure = d->kind == DeclKind::Function && d->name == "operator()" ? d->owning_scope : nullptr;
    for (const Scope* s = closure && closure->owning_decl ? closure->lambda_enclosing : nullptr; s; s = s->parent)
        if (const auto* const found = s->find_direct(callee.text))
            for (const Declaration* const v : *found) {
                const Node* const init = v && v->kind == DeclKind::Variable && v->ast_node
                    ? ast_helpers::child_at(*v->ast_node, 2) : nullptr;
                if (init && init->kind == NodeKind::LambdaExpr && init->text == closure->owning_decl->name) return v;
            }
    return nullptr;
}

// What the closure of `lambda` copied, each under its Capture: `all`, or only the constants of the function
// around it, which the body reads whatever the closure is ([expr.const]/5.9). False: it holds something else.
bool captured_values(const Node& lambda, bool all, int depth, const EvalCtx& ctx,
                     std::vector<std::pair<const Node*, FoldedValue>>& out) {
    const Node* const list = ast_helpers::child_at(lambda, 0);
    if (!list || list->kind != NodeKind::CaptureList) return false;
    for (const NodePtr& c : list->children) {
        const Node* const name = c ? ast_helpers::child_at(*c, 0) : nullptr;
        if (!name || name->kind != NodeKind::NameRef || c->punct_id == PunctuatorId::Ellipsis
            || c->keyword_id == KeywordId::This) return false;
        if (c->children.size() > 1 && c->children[1]) {
            out.emplace_back(c.get(), all && !c->is_pack ? eval(*c->children[1], depth + 1, ctx) : FoldedValue{});
            continue;
        }
        const Declaration* entity = name->resolved_decl;
        for (const Scope* s = entity && entity->ast_node == c.get() && entity->owning_scope ? entity->owning_scope->parent
                                                                                          : nullptr; s; s = s->parent)
            if (const auto* const found = s->find_direct(name->text)) {
                entity = found->size() == 1 ? found->front() : nullptr;
                break;
            }
        FoldedValue value;
        if (entity && entity->ast_node != c.get() && (entity->is_constexpr || (all && !c->is_pack))) {
            const NodePtr outer = deep_copy(*name);
            outer->resolved_decl = entity;
            value = eval(*outer, depth + 1, ctx);
        }
        if (!c->is_pack && !taken_as_it_is(*name, value)) value = {};
        out.emplace_back(c.get(), value);
    }
    return true;
}

// The value of a call of the constexpr function (or captureless lambda)
// `fn`, with the argument expressions `args`, its result converted to
// `ret_type` when one is declared. #1840: shared by the CallExpr leg and a
// built-in-looking operator the resolver pinned to an operator function.
// A call that the evaluation here has no value for, `g(3)` of a function with a local reference, and what the backend
// said to it. An answer that is read is asked for where a choice hangs on it (`AsksTheBackend`); the driver has it
// computed when there are functions to run, and lets everything be chosen again.
bool is_plain_string_literal(const Node& n) {   // of `char`
    return n.kind == NodeKind::StringLit && n.ud_suffix.empty() && character_literal_kind_of(n) == IntKind::Char;
}
struct CallOfTheBackend {
    struct Argument {
        FoldedValue value;
        NodePtr text;   // a string literal
    };
    const Node* function = nullptr;
    std::vector<Argument> args;
    std::optional<FoldedValue> value;   // `None`: it is no constant for the backend either
};
std::map<std::string, CallOfTheBackend>& calls_of_the_backend() {
    static std::map<std::string, CallOfTheBackend> calls;
    return calls;
}
int g_asks_the_backend = 0;
long g_calls_left_to_the_backend = 0;

// The value of the call of a function with `args`, as the backend has computed it. None where it has not. `function`
// tells its definition, null for a template's instance that is not made yet.
FoldedValue value_from_the_backend(const std::function<const Node*()>& function, const std::vector<const Node*>& args,
                                   int depth, const EvalCtx& ctx) {
    std::vector<CallOfTheBackend::Argument> values;
    for (const Node* a : args) {
        const Node* const text = a ? ast_helpers::peel_parens(a) : nullptr;
        const bool literal = text && is_plain_string_literal(*text);
        values.push_back({a && !literal ? eval(*a, depth, ctx) : FoldedValue{}, literal ? deep_copy(*text) : nullptr});
        if (!literal && values.back().value.kind != FoldedValue::Int && values.back().value.kind != FoldedValue::Bool) return {};
    }
    const Node* const fn = function();
    if (!fn) {
        ++g_calls_left_to_the_backend;
        return {};
    }
    std::string key = std::to_string(reinterpret_cast<std::uintptr_t>(fn));
    for (const auto& [a, text] : values)
        if (text) (key += ",\"" + std::to_string(text->text.size()) + ':') += text->text;
        else key += (a.kind == FoldedValue::Bool ? a.bool_val ? ",t" : ",f"
                                                 : "," + std::to_string(a.int_val) + ":" + std::to_string(static_cast<int>(a.ity)));
    auto& calls = calls_of_the_backend();
    auto found = calls.find(key);
    if (found == calls.end()) {
        if (!g_asks_the_backend) return {};
        found = calls.emplace(std::move(key), CallOfTheBackend{fn, std::move(values), std::nullopt}).first;
    }
    if (found->second.value) return *found->second.value;
    ++g_calls_left_to_the_backend;
    return {};
}

FoldedValue eval_function_body(const Node* fn, const Node* ret_type,
                               const std::vector<const Node*>& args, int depth,
                               const EvalCtx& ctx,
                               FoldedValue* self = nullptr,
                               Scope* body_scope = nullptr,
                               const Declaration* this_class = nullptr,
                               ConstexprFrame captured = {}) {
    const target::TargetInfo& ti = *ctx.ti;
    // `auto` is the type of what is returned, which the value has.
    if (ret_type && (ast_helpers::is_auto_builtin(*ret_type) || ast_helpers::is_decltype_auto(*ret_type))) ret_type = nullptr;
    const bool gives_nothing = ret_type && ret_type->kind == NodeKind::BuiltinType && ret_type->keyword_id == KeywordId::Void;
    const Node* body = nullptr;
    const Node* params = nullptr;
    for (const auto& child : fn->children) {
        if (child && child->kind == NodeKind::Block) body = child.get();
        if (child && child->kind == NodeKind::ParamList) params = child.get();
    }
    if (!params || !body) return {};
    const bool one_return = body->children.size() == 1 && body->children[0]
        && body->children[0]->kind == NodeKind::ReturnStmt
        && body->children[0]->children.size() == 1 && body->children[0]->children[0];
    // Calls of one evaluation, the outermost call's own included: `fib(40)`
    // is a constant expression no translator has to finish ([expr.const]/5).
    thread_local int active = 0;
    thread_local int calls = 0;
    struct Active {
        Active() { if (active++ == 0) calls = 0; }
        ~Active() { --active; }
    } active_guard;
    if (++calls > kMaxFoldedCalls) {
        ++g_constant_evaluations_cut;
        return {};
    }
    ConstexprFrame bound = std::move(captured);
    // A default argument is evaluated where the function is declared.
    if (!bind_parameters(*params, args, depth, ctx, outside(ctx, body_scope), bound)) return {};
    EvalCtx fresh = outside(ctx, body_scope);
    fresh.self = self;
    fresh.this_class = this_class;
    fresh.params = &bound;
    if (!gives_nothing) fresh.returns = ret_type;
    FoldedValue result;
    if (one_return) {
        result = returned_value(*body->children[0]->children[0], bound, depth + 1, fresh);
    } else {
        int budget = 512;
        const StmtResult r = exec_constexpr_stmt(*body, bound, depth + 1, fresh, result, budget);
        if (gives_nothing && r == StmtResult::Next) return int_of(ti, 0, IntKind::Int);
        if (r != StmtResult::Returned) return {};
    }
    return lasting(std::move(result));   // The type can be written in a copy of the function that is gone after the call.
}

// #1840 — does operator function `d` carry this operator's own name
// (`operator+` for `+`)? A rewritten candidate (`a != b` through
// `operator==`) is not a call of it.
bool pin_names_this_operator(const Declaration& d, const Node& expr) {
    constexpr std::string_view kw = "operator";
    // `operator|<P::E>`, made of a template
    std::string_view n = d.is_specialization && d.specialization_of ? d.specialization_of->name : d.name;
    if (n.size() <= kw.size() || n.substr(0, kw.size()) != kw) return false;
    n.remove_prefix(kw.size());
    while (!n.empty() && n.front() == ' ') n.remove_prefix(1);
    const std::string_view op = punct_spelling(expr.punct_id);
    return !op.empty() && n == op;
}


// The innermost enclosing namespace of the declaration whose scope is `s`
// ([basic.lookup.argdep]/3: an enumeration's associated namespace).
const Scope* innermost_namespace(const Scope* s) {
    while (s && s->kind != ScopeKind::Namespace && s->kind != ScopeKind::Global) s = s->parent;
    return s;
}

// #3253 — the class an enumeration whose enumerator is `en` is a member
// of ([basic.lookup.argdep]/3: an associated entity), or null for a
// namespace-scope or local enumeration. An unscoped enumeration's
// enumerators live in the enclosing scope; a scoped one's in its own,
// which is skipped.
const Declaration* enum_member_class(const Declaration& en) {
    for (const Scope* s = en.owning_scope; s; s = s->parent) {
        if (s->kind != ScopeKind::Class) return nullptr;
        if (s->ast_node && s->ast_node->kind == NodeKind::EnumDecl) continue;
        const Declaration* d = s->owning_decl;
        if (!d || !d->ast_node || d->ast_node->kind != NodeKind::ClassDecl)
            return nullptr;
        return d;
    }
    return nullptr;
}

// #1840 — what the folder can PROVE about an operand's type: an integral
// prvalue, or a prvalue of enumeration `enum_decl` (an enumerator, or a
// user operator returning the enumeration). Anything else is Unknown, and
// no user operator is provably viable on it.
struct OperandShape {
    enum Kind { Unknown, Integral, Enum } kind = Unknown;
    const Node* enum_decl = nullptr;
    bool lvalue = false;   // a constant object, which no `E&&` binds
};

// The enumeration of the constant object `e` names (`constexpr E ea = A;`),
// or null.
const Declaration* enumeration_of_constant_object(const Node& e) {
    if (e.kind != NodeKind::NameRef && e.kind != NodeKind::QualifiedName) return nullptr;
    const Declaration* d = constant_name_decl(e);
    if (!d || d->kind != DeclKind::Variable || !d->ast_node
        || d->ast_node->kind != NodeKind::VarDecl || d->ast_node->children.empty()
        || !d->ast_node->children[0]) return nullptr;
    const Node& type = *d->ast_node->children[0];
    if (!d->is_constexpr && !value_category::is_const_qualified_type(&type)) return nullptr;
    return enumeration_type_decl_named(type);
}

// The same, or that of the initializer of a constant declared `auto`.
const Declaration* enumeration_of_constant(const Node& e, const target::TargetInfo& ti) {
    if (const Declaration* d = enumeration_of_constant_object(e)) return d;
    const Node* init = e.kind == NodeKind::NameRef || e.kind == NodeKind::QualifiedName
        ? auto_constant_initializer(e) : nullptr;
    const auto type = init ? nttp_literal_type(*init, ti) : std::nullopt;
    return type ? type->enumeration : nullptr;
}

const Declaration* provable_user_operator(const Node& expr, const Node* enum_being_defined,
                                          int depth);

OperandShape shape_of_type(const Node* t) {
    OperandShape s;
    if (!t) return s;
    if (const Node* ed = enum_decl_of_type(t)) {
        s.kind = OperandShape::Enum;
        s.enum_decl = ed;
        return s;
    }
    if (const Node* b = nttp_param_builtin(*t); b && int_kind_of(*b)) s.kind = OperandShape::Integral;
    return s;
}

OperandShape operand_shape(const Node* e, const Node* enum_being_defined, int depth) {
    OperandShape s;
    while (e && e->kind == NodeKind::ParenExpr && !e->children.empty()) e = e->children[0].get();
    if (!e || depth > 8) return s;
    switch (e->kind) {
        case NodeKind::IntegerLit: case NodeKind::CharLit: case NodeKind::BoolLit:
        case NodeKind::SizeofExpr: case NodeKind::SizeofType:
            s.kind = OperandShape::Integral;
            return s;
        case NodeKind::BinaryOp: case NodeKind::UnaryOp: {
            if (const Declaration* f = provable_user_operator(*e, enum_being_defined, depth + 1))
                return shape_of_type(f->ast_node->children[0].get());
            if (e->resolved_decl) return s;   // a call the folder cannot prove: unknown
            // The built-in operator over integral / unscoped-enumeration
            // operands yields an integral prvalue.
            for (const auto& c : e->children) {
                const OperandShape o = operand_shape(c.get(), enum_being_defined, depth + 1);
                if (o.kind == OperandShape::Unknown
                    || (o.kind == OperandShape::Enum && is_scoped_enum(*o.enum_decl)))
                    return s;
            }
            s.kind = OperandShape::Integral;
            return s;
        }
        default:
            break;
    }
    if (const Declaration* t = enumeration_of_constant_object(*e)) {
        s.kind = OperandShape::Enum;
        s.enum_decl = t->ast_node;
        s.lvalue = true;
        return s;
    }
    const Declaration* en = enumerator_decl(*e);
    // [dcl.enum]/5: before its enumeration's closing brace an enumerator
    // has its initializer's type, which the folder does not track.
    if (!en || !en->enum_decl_node || en->enum_decl_node == enum_being_defined) return s;
    s.kind = OperandShape::Enum;
    s.enum_decl = en->enum_decl_node;
    return s;
}

// The enumeration a parameter type names: as `enum_decl_of_type` reads
// it, or — a qualified name whose last component the scope builder left
// unpinned (`operator|(N::E, N::E)` declared outside `N`) — that
// component looked up in the scope its pinned qualifier introduces.
const Node* param_enum_decl(const Node* t) {
    if (const Node* ed = enum_decl_of_type(t)) return ed;
    while (t && t->kind == NodeKind::QualifiedType && !t->children.empty()) t = t->children[0].get();
    if (!t || t->kind != NodeKind::QualifiedName || t->children.size() < 2) return nullptr;
    const Node* last = t->children.back().get();
    const Node* qual = t->children[t->children.size() - 2].get();
    if (!last || !qual || last->kind != NodeKind::NameRef || last->resolved_decl
        || !qual->resolved_decl || !qual->resolved_decl->introduced_scope)
        return nullptr;
    const Scope* sc = qual->resolved_decl->introduced_scope;
    const auto it = sc->by_name.find(std::string_view(last->text));
    if (it == sc->by_name.end()) return nullptr;
    const Node* found = nullptr;
    for (const Declaration* d : it->second) {
        if (!d || !d->ast_node || d->ast_node->kind != NodeKind::EnumDecl) continue;
        if (found && found != d->ast_node) return nullptr;
        found = d->ast_node;
    }
    return found;
}

// Does parameter type `t` PROVABLY accept the operand ([over.match.viable]):
// its own enumeration (by value, `const E&`, `E&&`) for a prvalue of that
// enumeration — `names_enum` is then set —, or an integral parameter for
// an integral prvalue or an unscoped enumeration's prvalue. Everything
// else (a class, whose converting constructors are not modelled, a
// non-const lvalue reference, a pointer, a floating or a dependent type)
// is not taken as viable: the operator then stays the built-in one.
bool param_provably_accepts(const Node* t, const OperandShape& op, bool& names_enum) {
    if (!t || op.kind == OperandShape::Unknown) return false;
    if (t->kind == NodeKind::ReferenceType) {
        if (t->children.empty() || !t->children[0]) return false;
        const Node* referred = t->children[0].get();
        const bool binds_prvalue = (t->punct_id == PunctuatorId::LogicalAnd && !op.lvalue)
            || (t->punct_id == PunctuatorId::Amp
                && value_category::is_const_qualified_type(referred));
        if (!binds_prvalue) return false;
        t = referred;
    }
    if (const Node* pe = param_enum_decl(t)) {
        if (op.kind != OperandShape::Enum || pe != op.enum_decl) return false;
        names_enum = true;
        return true;
    }
    // `decltype(sizeof(0))` (std::size_t spelled portably), through
    // pinned aliases.
    const Node* bare = t;
    for (int hop = 0; bare && hop < 16; ++hop) {
        bare = ast_helpers::peel_cv(bare);
        if (!bare || bare->kind == NodeKind::BuiltinType || bare->kind == NodeKind::DecltypeExpr)
            break;
        const Declaration* d = bare->resolved_decl;
        if (!d && bare->kind == NodeKind::QualifiedName && !bare->children.empty()
            && bare->children.back())
            d = bare->children.back()->resolved_decl;
        bare = (d && d->kind == DeclKind::Type && d->ast_node)
            ? ast_helpers::alias_target_of(*d->ast_node) : nullptr;
    }
    const bool integral_param =
        (bare && bare->kind == NodeKind::DecltypeExpr && !bare->children.empty()
         && bare->children[0]
         && (bare->children[0]->kind == NodeKind::SizeofExpr
             || bare->children[0]->kind == NodeKind::SizeofType))   // std::size_t
        || [&] { const Node* b = nttp_param_builtin(*t); return b && int_kind_of(*b); }();
    if (!integral_param) return false;
    return op.kind == OperandShape::Integral || !is_scoped_enum(*op.enum_decl);
}

// The parameter types of function `f`, or false when it has no plain
// parameter list taking `n` arguments.
bool operator_params(const Declaration& f, std::size_t n, std::vector<const Node*>& out) {
    if (!f.ast_node) return false;
    const Node* params = nullptr;
    for (const auto& c : f.ast_node->children)
        if (c && c->kind == NodeKind::ParamList) params = c.get();
    if (!params || params->children.size() != n) return false;
    for (const auto& p : params->children) {
        if (!p || p->kind != NodeKind::ParamDecl || p->children.empty()) return false;
        out.push_back(p->children[0].get());
    }
    return true;
}

bool declared_after(const Declaration& f, const Node& expr) {
    const std::uint32_t declared_at = f.first_decl_order ? f.first_decl_order : f.ast_node ? f.ast_node->tu_order : 0;
    return declared_at && expr.tu_order && declared_at > expr.tu_order;
}

// Is `f` a non-template constexpr operator function declared before
// `expr` ([basic.scope.pdecl]) whose every parameter provably accepts its
// operand, one of them being an operand's own enumeration
// ([over.match.oper]/3.2)? `later_too`: one declared after `expr` counts as well.
bool provably_viable(const Declaration& f, const Node& expr,
                     const std::vector<OperandShape>& ops, bool later_too = false) {
    if (f.kind != DeclKind::Function || f.is_template || !f.ast_node
        || f.ast_node->children.empty() || !f.ast_node->children[0]
        || !pin_names_this_operator(f, expr))
        return false;
    if (!later_too && declared_after(f, expr)) return false;
    std::vector<const Node*> params;
    if (!operator_params(f, ops.size(), params)) return false;
    bool names_enum = false;
    for (std::size_t i = 0; i < params.size(); ++i)
        if (!param_provably_accepts(params[i], ops[i], names_enum)) return false;
    return names_enum;
}

// #1840 — the operator FUNCTION an operator expression over enumeration
// operands PROVABLY calls, or null when the folder cannot prove one (the
// built-in operator's value then stands, as before #1840). The resolver's
// pin when there is one and it is provably viable (a pin to a candidate
// that is not — `std::ostream& operator<<(std::ostream&, Flag)` for
// `1 << Bit2` — is ignored); before resolution, the one provably viable
// `operator@` argument-dependent lookup finds in the enumeration's
// innermost enclosing namespace ([basic.lookup.argdep]/3). A provably
// viable candidate taking the enumeration exactly beats the built-in
// (or the program is ambiguous); two such candidates are left to the
// resolver.
const Declaration* provable_user_operator(const Node& expr, const Node* enum_being_defined,
                                          int depth) {
    if ((expr.kind != NodeKind::BinaryOp && expr.kind != NodeKind::UnaryOp)
        || expr.children.empty() || depth > 8)
        return nullptr;
    const std::string_view op = punct_spelling(expr.punct_id);
    if (op.empty()) return nullptr;
    std::vector<OperandShape> ops;
    const Node* first_enum = nullptr;
    for (const auto& c : expr.children) {
        ops.push_back(operand_shape(c.get(), enum_being_defined, depth + 1));
        if (ops.back().kind == OperandShape::Unknown) return nullptr;
        if (!first_enum && ops.back().kind == OperandShape::Enum) first_enum = ops.back().enum_decl;
    }
    if (!first_enum) return nullptr;
    if (const Declaration* d = expr.resolved_decl) {
        if (d->kind != DeclKind::Function) return nullptr;
        return provably_viable(*d, expr, ops, /*later_too=*/true) ? d : nullptr;   // The resolver saw where it is.
    }
    const Declaration* ed = nullptr;
    for (const auto& c : expr.children) {
        const Node* o = peel_sizeof_parens(c.get());
        const Declaration* en = o ? enumerator_decl(*o) : nullptr;
        if (en && en->enum_decl_node == first_enum) { ed = en; break; }
        const Declaration* type = o ? enumeration_of_constant_object(*o) : nullptr;
        if (type && type->ast_node == first_enum) { ed = type; break; }
    }
    if (!ed) return nullptr;   // the enumeration came from a call's result
    const Scope* ns = innermost_namespace(ed->owning_scope);
    if (!ns) return nullptr;
    const std::string name = "operator" + std::string(op);
    const Declaration* found = nullptr;
    // False when a second, distinct provably viable candidate appears:
    // the choice is the resolver's then.
    auto consider = [&](const Declaration* f) {
        if (!f || !provably_viable(*f, expr, ops)) return true;
        if (found && found->ast_node != f->ast_node) return false;
        found = f;
        return true;
    };
    if (const auto it = ns->by_name.find(std::string_view(name));
        it != ns->by_name.end()) {
        for (const Declaration* f : it->second)
            if (!consider(f)) return nullptr;
    }
    // #3253 — an enumeration that is a class MEMBER has that class as an
    // associated entity ([basic.lookup.argdep]/3), so argument-dependent
    // lookup finds the class's hidden friends too: `struct C { enum E {
    // A, B }; friend constexpr int operator|(E, E); };` makes `C::A |
    // C::B` that call in an array bound, an enumerator, a template
    // argument, as overload resolution does at run time.
    if (const Declaration* cls = enum_member_class(*ed)) {
        for (const Declaration* f : cls->hidden_friends)
            if (f && f->name == name && !consider(f)) return nullptr;
    }
    return found;
}

// Can the change of `x` be seen through the argument `a`?
bool may_be_part_of(const Node& a, const Node& x) {
    if (a.kind == NodeKind::ThisExpr) return true;
    if (a.kind == NodeKind::NameRef) {
        const Node* root = &x;
        while (!root->children.empty() && root->children[0]) root = root->children[0].get();
        return root->kind == NodeKind::ThisExpr ? !a.resolved_decl || a.resolved_decl->owning_scope == nullptr
                                                      || a.resolved_decl->owning_scope->kind == ScopeKind::Class
                                                : root->text == a.text;
    }
    return std::any_of(a.children.begin(), a.children.end(), [&](const NodePtr& c) { return c && may_be_part_of(*c, x); });
}

// `x.f(args)`, the call `call`, where `object` is what is known of `x`. `may_override`: `f` is not qualified, `x.I::f()`.
// `copy`: the function to call, made of the template `d`.
FoldedValue eval_member_function(const Declaration* d, const Node& x, const FoldedValue& object, bool may_override,
                                 const std::vector<const Node*>& args, int depth, const EvalCtx& ctx, const Node& call,
                                 const SelectedDefinition* copy = nullptr) {
    // `i.f()` calls the function of the object's class, `i.I::f()` that of `I`.
    const bool of_class = object.kind == FoldedValue::Object && object.held->object.init->kind == NodeKind::InitList
        && !is_array(object.held->object);
    const ConstantSubobject* const held = of_class ? &object.held->object : nullptr;
    const ConstantSubobject* const complete = held && held->complete ? held->complete.get() : held;
    const Node* const made = complete ? complete->type : type_of_complete_object(x, depth);
    const Declaration* const cls = d ? class_of_object(made, *d) : nullptr;
    if (d && may_override && !copy && may_be_virtual(*d)) d = final_overrider(*d, cls);
    const Node* const fn = copy ? copy->tree.get() : d ? d->ast_node.get() : nullptr;
    if (!d || d->kind != DeclKind::Function || (!d->is_constexpr && !d->is_consteval) || (d->is_template && !copy)
        || !fn || fn->kind != NodeKind::FuncDef || fn->children.empty() || !fn->children[0]
        || ast_helpers::has_explicit_object_parameter(*fn) || too_deep(depth)) return {};
    Scope* const scope = copy ? copy->scopes.front().get() : d->introduced_scope;
    if (d->is_static_member) return eval_function_body(fn, fn->children[0].get(), args, depth, ctx, nullptr, scope);
    FoldedValue self;
    bool whole = false;
    if (of_class) {
        ConstantSubobject part = base_subobject(*held, class_with_member(*d));
        if (!part.init) part = base_subobject(*complete, class_with_member(*d));
        whole = complete == held && part.init == held->init;
        if (!part.init && cls && cls->bases.empty()) {
            part = *held;
            whole = true;
        }
        self = object_value(std::move(part), whole ? object.held->designated : nullptr);
    }
    // Of an object that is not understood no member has a value:
    // `return V;` of `std::integral_constant` reads none.
    const bool known = self.kind == FoldedValue::Object;
    if (!known && !names_or_makes_an_object(x, depth, ctx)) return {};
    const std::shared_ptr<const HeldValue> before = self.held;
    const FoldedValue v = eval_function_body(fn, fn->children[0].get(), args, depth, ctx, known ? &self : nullptr, scope, cls);
    if (self.held == before || v.kind == FoldedValue::None) return v;
    // The function has changed the object.
    if (!ctx.effect || ctx.effect->call != &call || !whole
        || std::any_of(args.begin(), args.end(), [&](const Node* a) { return may_be_part_of(*a, x); })) return {};
    ctx.effect->object = self;
    ctx.effect->changed = true;
    return v;
}

// #1840 — the value of an operator expression that provably calls the
// operator function `d`: a call of it with the operands as its
// arguments. Only a constexpr function defined here; unknown otherwise,
// and the caller then answers with the built-in operator, as before.
FoldedValue eval_operator_call(const Declaration& d, const Node& expr, int depth,
                               const EvalCtx& ctx) {
    if ((!d.is_constexpr && !d.is_consteval) || !d.ast_node
        || d.ast_node->kind != NodeKind::FuncDef || too_deep(depth))
        return {};
    std::vector<const Node*> operands;
    for (const auto& c : expr.children) {
        if (!c) return {};
        operands.push_back(c.get());
    }
    return eval_function_body(d.ast_node, d.ast_node->children[0].get(), operands,
                              depth, ctx);
}

// Where the template argument or the bound being folded is written (`ArgumentsWrittenIn`).
static thread_local std::optional<const Scope*> g_arguments_written_in;

// Where the expression that `ctx` evaluates is written; null where that is not known.
Scope* written_in(const EvalCtx& ctx) {
    if (ctx.call_scope) return ctx.call_scope;
    if (Scope* const at = const_cast<Scope*>(g_arguments_written_in.value_or(nullptr)); at || !ctx.enum_decl) return at;
    return scope_of_enumeration(*ctx.enum_decl);
}

// The value of an operator expression with an object of a class for an operand: that of the
// operator function it calls. `built_in`: it calls none.
FoldedValue eval_class_operator(const Node& expr, int depth, const EvalCtx& ctx, bool* built_in = nullptr) {
    const auto may_be_object = [&](const NodePtr& c) {
        const Node* const o = c ? ast_helpers::peel_parens(c.get()) : nullptr;
        return o && (o->kind == NodeKind::CallExpr || o->kind == NodeKind::NameRef || o->kind == NodeKind::QualifiedName
                     || known_value(*c, ctx) || (o->kind == NodeKind::UnaryOp && o->punct_id == PunctuatorId::Star)
                     || o->kind == NodeKind::MemberAccess || o->kind == NodeKind::SubscriptExpr);
    };
    if (!ctx.selected_definition || too_deep(depth)
        || std::none_of(expr.children.begin(), expr.children.end(), may_be_object)
        || tree_has_dependent_name_ref(expr)) return {};
    std::vector<const Node*> operands;
    for (const auto& c : expr.children) {
        if (!c) return {};
        operands.push_back(c.get());
    }
    if (const Declaration* const d = expr.resolved_decl) {
        if (d->kind != DeclKind::Function || d->is_template) return {};
        if (expr.is_reversed_operands) std::reverse(operands.begin(), operands.end());
        FoldedValue v;
        if (!d->owning_scope || d->owning_scope->kind != ScopeKind::Class || d->declared_as_friend) {
            if ((d->is_constexpr || d->is_consteval) && d->ast_node && d->ast_node->kind == NodeKind::FuncDef)
                v = eval_function_body(d->ast_node, d->ast_node->children[0].get(), operands, depth, ctx, nullptr, d->introduced_scope);
        } else if (d->ast_node && !ast_helpers::has_explicit_object_parameter(*d->ast_node)) {
            v = eval_member_function(d, *operands[0], eval(*operands[0], depth + 1, ctx),
                                     /*may_override=*/true, {operands.begin() + 1, operands.end()}, depth, ctx, expr);
        }
        if (expr.is_rewritten_spaceship)
            return v.kind == FoldedValue::Ordering && expr.punct_id != PunctuatorId::Spaceship
                ? compare_category_with_zero(expr.punct_id, v, !expr.is_reversed_operands) : FoldedValue{};
        if (v.kind == FoldedValue::Bool && expr.is_rewritten_eq && expr.punct_id == PunctuatorId::NotEqual) v.bool_val = !v.bool_val;
        return v;
    }
    const SelectedDefinition def = (*ctx.selected_definition)(expr, written_in(ctx));
    if (built_in) *built_in = def.built_in;
    if (def.tree)
        return def.tree->children.empty() || !def.tree->children[0] ? FoldedValue{}
            : eval_function_body(def.tree.get(), def.tree->children[0].get(), operands, depth, ctx, nullptr, def.scopes.front().get());
    if (def.function) return eval_operator_call(*def.function, expr, depth, ctx);
    // A member, a rewritten candidate or one with the operands exchanged ([over.match.oper]/3.4).
    if (!ctx.symbols || std::none_of(operands.begin(), operands.end(), [&](const Node* o) {
            const FoldedValue* const v = known_value(*o, ctx);
            return v && v->kind == FoldedValue::Object; })) return {};
    // An lvalue by a name says its type through the class of its value: nothing may have read the name yet.
    Node asked;
    copy_node_payload(asked, expr);
    for (const Node* o : operands) {
        const FoldedValue* const v = known_value(*o, ctx);
        const Node* const x = ast_helpers::peel_parens(o);
        const Declaration* const cls = v && v->kind == FoldedValue::Object && !is_array(v->held->object)
                && (x->kind == NodeKind::QualifiedName || x->kind == NodeKind::InitList || x->kind == NodeKind::SubscriptExpr)
            ? plain_class_of(v->held->object.type) : nullptr;
        asked.children.push_back(cls ? cast_to_constant(name_of_class(*cls, *o), *o) : deep_copy(*o));
    }
    const OperatorChoice choice = choose_operator(asked, *ctx.symbols, written_in(ctx), &expr);
    if (!choice.function) return {};
    if (choice.reversed) std::reverse(operands.begin(), operands.end());
    FoldedValue v;
    if (choice.member) {
        v = eval_member_call(*operands[0], choice.function->name, {operands.begin() + 1, operands.end()}, depth, ctx);
    } else if (choice.function->is_template) {
        if (operands.size() != 2) return {};
        const PunctuatorId as = !choice.rewritten ? expr.punct_id
            : expr.punct_id == PunctuatorId::Equal || expr.punct_id == PunctuatorId::NotEqual ? PunctuatorId::Equal : PunctuatorId::Spaceship;
        Node called;
        called.kind = NodeKind::BinaryOp;
        called.punct_id = as;
        called.start_loc = expr.start_loc;
        called.end_loc = expr.end_loc;
        called.tu_order = expr.tu_order;
        for (const Node* o : operands) called.children.push_back(deep_copy(*o));
        const SelectedDefinition of = (*ctx.selected_definition)(called, written_in(ctx));
        if (!of.tree || of.tree->children.empty() || !of.tree->children[0]) return {};
        v = eval_function_body(of.tree.get(), of.tree->children[0].get(), operands, depth, ctx, nullptr, of.scopes.front().get());
    } else {
        const Declaration& f = *choice.function;
        if ((!f.is_constexpr && !f.is_consteval) || !f.ast_node || f.ast_node->kind != NodeKind::FuncDef) return {};
        v = eval_function_body(f.ast_node, f.ast_node->children[0].get(), operands, depth, ctx, nullptr, f.introduced_scope);
    }
    if (!choice.rewritten || expr.punct_id == PunctuatorId::Equal) return v;
    if (expr.punct_id == PunctuatorId::NotEqual)
        return v.kind == FoldedValue::Bool ? FoldedValue{FoldedValue::Bool, 0, !v.bool_val} : FoldedValue{};
    return v.kind == FoldedValue::Ordering && expr.punct_id != PunctuatorId::Spaceship
        ? compare_category_with_zero(expr.punct_id, v, !choice.reversed) : FoldedValue{};
}

// Is `f` a template over the types of the operands, `template <class V> int operator|(V, V)`? Not of
// `1 | A`, two types for one parameter.
bool takes_operands(const Declaration& f, const std::vector<OperandShape>& ops) {
    std::vector<const Node*> params;
    if (f.kind != DeclKind::Function || !f.is_template || !operator_params(f, ops.size(), params)) return false;
    for (std::size_t i = 0; i < params.size(); ++i) {
        const Node*& t = params[i];
        while (t && (t->kind == NodeKind::ReferenceType || t->kind == NodeKind::QualifiedType) && !t->children.empty())
            t = t->children[0].get();
        if (!t || t->kind != NodeKind::NameRef || !(t->is_dependent
                || (t->resolved_decl && t->resolved_decl->kind == DeclKind::TemplateParam))) return false;
        for (std::size_t k = 0; k < i; ++k)
            if (params[k]->text == t->text && ops[k].kind != OperandShape::Unknown && ops[i].kind != OperandShape::Unknown
                && (ops[k].kind != ops[i].kind || ops[k].enum_decl != ops[i].enum_decl)) return false;
    }
    return true;
}

// #1840 — is a provably viable `operator@` for `expr` declared in some
// namespace of the program (`ns` and the namespaces nested in it)?
bool some_namespace_declares_viable_operator(const Scope& ns, const Node& expr,
                                             const std::vector<OperandShape>& ops,
                                             const std::string& name, bool later_too = false) {
    if (const auto it = ns.by_name.find(std::string_view(name)); it != ns.by_name.end())
        for (const Declaration* f : it->second)
            if (f && provably_viable(*f, expr, ops, later_too)) return true;
    return std::any_of(ns.nested_namespaces.begin(), ns.nested_namespaces.end(), [&](const Scope* n) {
        return some_namespace_declares_viable_operator(*n, expr, ops, name, later_too);
    });
}

// #3253 — an operator over enumeration operands for which `provable_user_operator` has no
// function: the one that the overload resolution selects, a template or one that the
// enumeration's namespace does not have.
struct UnprovenOperator {
    std::vector<OperandShape> ops;
    const Scope* enumeration = nullptr;   // where it is declared; null: the operator is known
};

// Its value. Without one and with an `enumeration` left in `op`, nobody could be asked here, or
// the place of the expression is not known: `may_call_unseen_operator`.
FoldedValue eval_unproven_operator(const Node& expr, int depth, const EvalCtx& ctx, UnprovenOperator& op) {
    if (expr.resolved_decl) return {};
    const Scope* root = nullptr;
    for (const auto& c : expr.children) {
        op.ops.push_back(operand_shape(c.get(), ctx.enum_decl, 1));
        const Node* const o = op.ops.back().kind == OperandShape::Enum && !root ? peel_sizeof_parens(c.get()) : nullptr;
        const Declaration* d = o ? enumeration_of_constant_object(*o) : nullptr;
        if (o && !d) d = enumerator_decl(*o);
        if (d) root = d->owning_scope;
    }
    if (!root) return {};
    if (ctx.selected_definition) {
        bool built_in = false;
        const FoldedValue v = eval_class_operator(expr, depth, ctx, &built_in);
        if (v.kind != FoldedValue::None || built_in || written_in(ctx)) return v;
    }
    op.enumeration = root;
    return {};
}

// Does the program have a function that `op` may be a call of, so that the built-in operator is
// not the answer? To ask only where the built-in one has a value: it looks into every namespace.
bool may_call_unseen_operator(const UnprovenOperator& op, const Node& expr, const EvalCtx& ctx) {
    if (!op.enumeration) return false;
    const std::string name = "operator" + std::string(punct_spelling(expr.punct_id));
    const Scope* const associated = innermost_namespace(op.enumeration);
    const Scope* root = nullptr;
    bool open = false;
    for (const Scope* at = op.enumeration; at; at = at->parent) {
        root = at;
        // One declared later is found in the namespace of the enumeration alone, from an instance.
        if (const auto* const named = at->find_direct(name))
            open = open || std::any_of(named->begin(), named->end(), [&](const Declaration* f) {
                return f && (at == associated || !declared_after(*f, expr)) && takes_operands(*f, op.ops);
            });
    }
    open = open || some_namespace_declares_viable_operator(*root, expr, op.ops, name, ctx.substituted);
    // Where a reader asks for nothing but a value, the compilation still says that none is viable.
    if (open && !ctx.selected_definition && g_enumerator_initializers)
        open = !g_enumerator_initializers->calls(expr, written_in(ctx)).built_in;
    return open;
}

// What `n`, a name in the class `cls` that nothing is bound to yet, names there: `k` or `A::k` of the base
// `A<int*>`, which was no class when the names of `cls` were looked up.
const Declaration* inherited_constant(const Node& n, const Declaration& cls) {
    if (n.kind == NodeKind::NameRef) return n.resolved_decl || n.is_dependent ? nullptr : plain_class_member(&cls, n.text);
    const Node* const head = n.kind == NodeKind::QualifiedName && !n.children.empty() ? n.children[0].get() : nullptr;
    const Declaration* const named = head && head->kind == NodeKind::NameRef ? head->resolved_decl : nullptr;
    if (!named || !named->is_template) return nullptr;   // (a declaration of `k` is that of the pattern)
    const Declaration* found = &cls;
    for (const NodePtr& part : n.children)
        found = part && part->kind == NodeKind::NameRef ? plain_class_member(found, part->text) : nullptr;
    return found && found->kind != DeclKind::Type ? found : nullptr;
}

// The value of the constant that `name` names, of a type that is no integral one.
FoldedValue eval_other_constant(const Node& name, int depth, const EvalCtx& ctx) {
    const Declaration* const d = constant_name_decl(name);
    if (!d || d->kind != DeclKind::Variable || !d->is_constexpr || !d->ast_node || d->ast_node->kind != NodeKind::VarDecl
        || d->ast_node->children.size() < 2 || !d->ast_node->children[0]) return {};
    const Node& type = *d->ast_node->children[0];
    const Node* const named = type_named(&type);
    if (!named || volatile_object_type(&type) || ast_helpers::is_auto_builtin(*named)
        || (!d->is_static_member && scope_pred::is_class(d->owning_scope))) return {};
    const bool reference = named->kind == NodeKind::ReferenceType;
    // The KEY leg keeps the name of a constant of an enumeration, and that of what a reference is bound to.
    const Node* const of = reference && !named->children.empty() ? named->children[0].get() : &type;
    if (ctx.leg != EnumLeg::Any && !ctx.params && is_scalar_type(*of) && (reference || enumeration_type_decl_named(*type_named(of)))) return {};
    static const Node nothing = [] {   // `constexpr S s;`
        Node n;
        n.kind = NodeKind::InitList;
        return n;
    }();
    const Node* init = d->ast_node->children.size() > 2 ? d->ast_node->children[2].get() : nullptr;
    if (!d->member_specializations.empty() && name.kind == NodeKind::QualifiedName) {
        const MemberConstant own = member_constant_of_instance(name, *d, *ctx.ti);
        if (own.unknown) return {};
        if (own.specialization) init = own.specialization->children[2].get();
    }
    Scope* const in = d->owning_scope && scope_pred::is_class(d->owning_scope) && !scope_inside_template(d->owning_scope)
        ? const_cast<Scope*>(d->owning_scope) : nullptr;
    const FoldedValue v = init ? read_constant(type, *init, depth, ctx, in)
        : is_scalar_type(type) || reference ? FoldedValue{} : object_value(object_of(type, nothing, depth + 1, outside(ctx, in)));
    if (v.kind != FoldedValue::Object || (reference && v.held->designated)) return v;
    return object_value(v.held->object, designator_of(name, depth, ctx));
}

FoldedValue eval(const Node& expr, int depth, const EvalCtx& ctx) {
    const target::TargetInfo& ti = *ctx.ti;
    if (const FoldedValue* const v = known_value(expr, ctx)) return *v;
    switch (expr.kind) {
        case NodeKind::NameRef:
        case NodeKind::QualifiedName: {
            // A parameter of the constexpr function being folded: the
            // name pinned to its ParamDecl, or (a body name lookup has
            // not pinned) spelled like it — a parameter is the
            // innermost declaration a one-return body can name.
            if (expr.kind == NodeKind::NameRef && ctx.params) {
                if (const FoldedValue* v = frame_value(*ctx.params, expr)) return *v;
            }
            // #2711 — inside a constexpr member function folded for a
            // constant object, an unqualified name of a non-static data
            // member reads that object's member ([class.mfct.non.static]/2).
            if (may_name_own_member(expr, ctx)) {
                const ConstantSubobject member = member_subobject(*this_object(ctx), expr.text, ctx);
                if (member.type && member.init) return value_of(member, expr, depth + 1, ctx);
            }
            // An earlier enumerator of the list being folded (EvalCtx).
            if (expr.kind == NodeKind::NameRef && ctx.siblings
                && ctx.sibling_vals && !expr.text.empty()) {
                for (std::size_t k = ctx.declared; k-- > 0;) {
                    const Node* sib = (*ctx.siblings)[k];
                    if (sib && !sib->children.empty() && sib->children[0]
                        && sib->children[0]->kind == NodeKind::NameRef
                        && sib->children[0]->text == expr.text) {
                        return (*ctx.sibling_vals)[k];
                    }
                }
            }
            // #1186 — [temp.type]/1: two template-ids name the same
            // entity iff their non-type arguments have IDENTICAL
            // VALUES, so the name of an integral constant object is a
            // stand-in for its value and must fold to it. Without this
            // leg `Box<int>` and `Box<char>`, whose member `Arr<n>`
            // names the per-instance `static constexpr int n =
            // sizeof(T);`, both file the key `Arr<n>` and the second
            // silently runs the first's body.
            if (too_deep(depth)) return {};
            if (const Scope* const in = ctx.call_scope; in && scope_pred::is_class(in) && in->owning_decl) {
                if (const Declaration* const member = inherited_constant(expr, *in->owning_decl)) {
                    Node name;
                    name.kind = NodeKind::NameRef;
                    name.text = member->name;
                    name.start_loc = expr.start_loc;
                    name.end_loc = expr.end_loc;
                    name.resolved_decl = const_cast<Declaration*>(member);
                    return eval(name, depth + 1, ctx);
                }
            }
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
                // n1-r2 — a name PINNED to an enumerator of the list
                // being folded (a QUALIFIED sibling, `E::A0`, `S::K`,
                // which the by-name arm above does not read) answers
                // from that list: its value was computed already
                // (F1 — refolding it here restarted the list fold,
                // exponentially). A pin to the one being declared or a
                // LATER one is REFUSED (F2): [basic.scope.pdecl]/3 —
                // an enumerator is declared after its definition, so
                // `A = B` in `enum { A = B, B = 1 }` cannot name that
                // `B`; the resolver pins it there anyway (it ignores
                // the point of declaration), and folding the later
                // value would be a guess — no value, loud instead.
                if (ctx.siblings && ctx.sibling_vals) {
                    const std::vector<const Node*>& sibs = *ctx.siblings;
                    for (std::size_t k = 0; k < sibs.size(); ++k) {
                        if (sibs[k] != ed->ast_node) continue;
                        if (k < ctx.declared
                            && k < ctx.sibling_vals->size()) {
                            return (*ctx.sibling_vals)[k];
                        }
                        return {};
                    }
                }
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
                return fold_enumerator(ti, *ed, depth, ctx.leg);
            }
            const Node* type = integral_object_type(expr);
            // A constant of an enumeration has a value of the underlying type. The KEY
            // leg keeps the name, as it keeps an enumerator (see `EnumLeg`).
            NodePtr storage;
            if (!type && ctx.leg == EnumLeg::Any) {
                if (const Declaration* e = enumeration_of_constant(expr, ti))
                    type = enum_underlying_type(*e->ast_node, storage, ti);
            }
            if (const Node* init = type ? nullptr : auto_constant_initializer(expr)) {
                if (integral_as_written(*init, ctx)) return read_promoted(*init, depth, ctx);
                // The type of a number is not known here.
                const FoldedValue v = read_promoted(*init, depth, ctx);
                return v.kind == FoldedValue::Int || v.kind == FoldedValue::Bool ? FoldedValue{} : v;
            }
            if (!type) return eval_other_constant(expr, depth, ctx);
            const Node* init = constant_var_initializer(expr);
            const Declaration* const d = constant_name_decl(expr);
            if (d && !d->member_specializations.empty()
                && expr.kind == NodeKind::QualifiedName) {
                const MemberConstant own = member_constant_of_instance(expr, *d, ti);
                if (own.unknown) return {};
                if (own.specialization) init = own.specialization->children[2].get();
            }
            if (!init) return {};
            Scope* const in = d && scope_pred::is_class(d->owning_scope) && !scope_inside_template(d->owning_scope)
                ? const_cast<Scope*>(d->owning_scope) : nullptr;
            return read_constant(*type, *init, depth, ctx, in);
        }
        case NodeKind::SubscriptExpr:
        case NodeKind::MemberAccess: {
            const ConstantSubobject member = constant_subobject(expr, depth, ctx);
            if (member.type && member.init) return value_of(member, expr, depth, ctx);
            if (expr.children.size() != 2 || !expr.children[0] || !expr.children[1]) return {};
            if (expr.kind == NodeKind::MemberAccess) {   // `x.k` of a static member
                const Declaration* const d = expr.children[1]->resolved_decl;
                return d && d->is_static_member && d->kind == DeclKind::Variable ? eval(*expr.children[1], depth + 1, ctx) : FoldedValue{};
            }
            const FoldedValue object = eval(*expr.children[0], depth + 1, ctx);
            if (object.kind != FoldedValue::Object || is_array(object.held->object) || too_deep(depth)) return {};
            const EvalCtx::Known known{expr.children[0].get(), &object, ctx.known};
            EvalCtx with = ctx;
            with.known = &known;
            return eval_member_call(*expr.children[0], "operator[]", {expr.children[1].get()}, depth, with);
        }
        case NodeKind::StringLit: {
            if (!expr.ud_suffix.empty()) return {};
            // An array of characters that nobody else owns ([lex.string]/8).
            const IntKind unit = ast_literals::encoding_kind(expr);
            const std::size_t size = ti.int_rep(unit).size;
            if (!size) return {};
            auto array = std::make_shared<Node>();
            array->kind = NodeKind::ArrayType;
            array->children.push_back(int_kind_type_node(unit, expr));
            array->children.push_back(make_int_lit(ti, static_cast<std::int64_t>(expr.text.size() / size + 1), expr, ti.size_type));
            const std::shared_ptr<const Node> text = deep_copy(expr);
            const Node* const type = array.get();
            return object_value({type, text.get(), text, std::move(array)}, text);
        }
        case NodeKind::NullPtrLit:
            return address_of(nullptr);
        case NodeKind::FloatLit:
            return real_value(expr, ti);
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
            // `alignof` is its own question (#2300 T4).
            std::int64_t sz = builtin_sizeof_or_alignof(expr, ti);
            if (sz < 0 && ctx.sizeof_query && *ctx.sizeof_query) {
                if (const auto answer = (*ctx.sizeof_query)(expr)) sz = *answer;
            }
            // `sizeof(t)` of a parameter or a local variable of the function that is evaluated: of its declared type.
            // So is `sizeof(decltype(t))`.
            const Node* name = sz < 0 && ctx.params && expr.children.size() == 1 && expr.children[0]
                ? ast_helpers::peel_parens(expr.children[0].get()) : nullptr;
            if (name && name->kind == NodeKind::DecltypeExpr && name->children.size() == 1 && name->children[0])
                name = ast_helpers::peel_parens(name->children[0].get());
            const std::size_t slot = name && name->kind == NodeKind::NameRef ? frame_slot(*ctx.params, *name) : SIZE_MAX;
            if (slot < (ctx.params ? ctx.params->size() : 0)) {
                const Node* const declared = (*ctx.params)[slot].first;
                const Node* type = declared->children.empty() ? nullptr : declared->children[0].get();
                if (type && type->kind == NodeKind::ReferenceType) type = ast_helpers::child_at(*type, 0);
                if (!type || type_contains_auto_anchor(*type)) return {};
                NodePtr spelled = deep_copy(*type);
                // A parameter `int a[3]` is a pointer ([dcl.fct]/5).
                const Node* const written = type == declared->children[0].get() && declared->kind == NodeKind::ParamDecl
                    ? through_pinned_aliases(type) : nullptr;
                if (written && written->kind == NodeKind::ArrayType) {
                    spelled = std::make_unique<Node>();
                    spelled->kind = NodeKind::PointerType;
                    spelled->children.push_back(deep_copy(*written->children[0]));
                }
                Node of_type;
                of_type.kind = NodeKind::SizeofType;
                of_type.keyword_id = expr.keyword_id;
                of_type.text = expr.text;
                of_type.children.push_back(std::move(spelled));
                sz = builtin_sizeof_or_alignof(of_type, ti);
                if (sz < 0 && ctx.sizeof_query && *ctx.sizeof_query) sz = (*ctx.sizeof_query)(of_type).value_or(-1);
            }
            // #2893 — an enumeration type, an enumerator and a prvalue of
            // an enumeration: its underlying type's size ([expr.sizeof]/1)
            // — except an enumerator of the list being folded, whose type
            // is not the enumeration's yet ([dcl.enum]/5).
            if (sz < 0) {
                bool in_list = false;
                sz = listed_enumerator_sizeof(expr, ctx, in_list);
                if (sz < 0 && !in_list) sz = enum_sizeof_or_alignof(expr, ti);
            }
            // #1852 — an integral prvalue operand built from literals and
            // built-in operators (`sizeof (0 ? 'a' : 1L)`): its type's size.
            // `sizeof(decltype(e))` is `sizeof(e)`. Not yet where the operand, `static_cast<int>(f<T>())`, may be
            // ill-formed for a `T`.
            if (sz < 0 && expr.children.size() == 1 && expr.children[0] && !tree_has_dependent_name_ref(*expr.children[0])) {
                const Node* operand = expr.children[0].get();
                if (operand->kind == NodeKind::DecltypeExpr && operand->children.size() == 1
                    && operand->children[0]) operand = operand->children[0].get();
                if (const std::optional<IntKind> k = prvalue_int_kind(*operand, ti)) {
                    const target::ScalarRep rep = ti.int_rep(*k);
                    if (rep.size)
                        sz = expr.keyword_id == KeywordId::Alignof ? asked_alignment(expr, rep.size, rep.align) : rep.size;
                }
            }
            if (sz < 0) return {};
            // [expr.sizeof]/6, [expr.alignof]/2
            return int_of(ti, sz, ti.size_type);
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
            const FoldedValue operand = eval(*expr.children[1], depth, ctx);
            if (operand.kind == FoldedValue::None) {
                const FoldedValue p = pointer_operand_as_bool(ti, expr.children[0].get(), *expr.children[1]);
                if (p.kind != FoldedValue::None) return p;
            }
            if (!is_scalar_type(*expr.children[0]) || (type_named(expr.children[0].get())->kind == NodeKind::PointerType)) {
                const Node* const as = type_named(expr.children[0].get());
                if (!as || operand.kind == FoldedValue::None || as->kind == NodeKind::DecltypeExpr) return {};
                const EvalCtx::Known known{expr.children[1].get(), &operand, ctx.known};
                EvalCtx with = ctx;
                with.known = &known;
                return ctx.leg == EnumLeg::Any || ctx.params || operand.kind > FoldedValue::Bool
                    ? initialized(*expr.children[0], *expr.children[1], depth + 1, with) : FoldedValue{};
            }
            const Node* to = expr.children[0].get();
            NodePtr denoted;
            // `static_cast<decltype(3L + 1)>(x)`
            if (to->kind == NodeKind::DecltypeExpr)
                if (const std::optional<IntKind> k = prvalue_int_kind(expr, ti))
                    to = (denoted = int_kind_type_node(*k, *to)).get();
            const FoldedValue r = cast_to_builtin(ti, to, operand);
            if (r.kind != FoldedValue::None || ctx.leg != EnumLeg::Any) {
                return r;
            }
            // #2058 — a cast to an ENUMERATION ([expr.static.cast]/10):
            // the operand converted to the enum's underlying type. A
            // VALUE question only (`EnumLeg::Any`, `nttp_value`): the
            // KEY leg keeps `(E)4` as written, exactly as it keeps a
            // namespace-scope enumerator (#1040 — see `EnumLeg`).
            if (const Node* ed = enum_decl_of_type(expr.children[0].get())) {
                NodePtr storage;
                if (const Node* ut = enum_underlying_type(*ed, storage, ti)) {
                    return cast_to_builtin(ti, ut, operand);
                }
            }
            return r;
        }
        case NodeKind::CallExpr: {
            // #1833 — a scalar FUNCTIONAL cast `T(x)` / `T{x}` / `T()`
            // ([expr.type.conv]/2: `T(x)` is `(T)x`; `T()` / `T{}` is
            // value-initialisation, 0) with a builtin integral `T`: the
            // same conversion as the cast leg above, so `char(300)` is 44
            // and `bool(300)` true, never the operand relabelled.
            if (expr.children.size() != 2 || !expr.children[0]
                || !expr.children[1]) {
                return {};
            }
            const Node* callee = expr.children[0].get();
            const Node& args = *expr.children[1];
            // Wave d13 residue — the functional cast `E(1)` to an
            // ENUMERATION is `(E)1` ([expr.type.conv]/2), so it answers
            // the VALUE question as the cast leg does (`EnumLeg::Any`
            // only — the key leg keeps it as written, like `(E)1`):
            // `ebox<E(1)>` is `ebox<E::b>`.
            // `E{1}` as well ([dcl.init.list]/3.8); `E()` and `E{}` are 0.
            if (ctx.leg == EnumLeg::Any
                && (args.kind == NodeKind::ArgList || args.kind == NodeKind::InitList)
                && (args.children.empty()
                    || (args.children.size() == 1 && args.children[0]
                        && args.children[0]->kind != NodeKind::PackExpansion))) {
                if (const Node* ed = enum_decl_of_type(callee)) {
                    NodePtr storage;
                    if (const Node* ut = enum_underlying_type(*ed, storage, ti)) {
                        return cast_to_builtin(
                            ti, ut, args.children.empty() ? int_of(ti, 0, IntKind::Int)
                                                          : eval(*args.children[0], depth, ctx));
                    }
                    return {};
                }
            }
            if (plain_class_of(callee) || callee->kind == NodeKind::ArrayType) {
                if (args.kind != NodeKind::InitList && args.kind != NodeKind::ArgList) return {};
                return object_value(object_of(*callee, args, depth + 1, ctx));
            }
            if (waits_for_class(*callee, ctx)) return {};
            if (!nttp_param_builtin(*callee)) {
                // A pinned constexpr function whose entire body is one
                // return expression needs no statement interpreter.
                // #2945 — its parameters of builtin integral / bool type
                // are bound to the arguments' values (each converted to
                // the parameter's type, [expr.call]/7); a parameter of
                // any other type or a variadic one keeps the
                // call unknown, as does every other body. Recursion is
                // bounded by `depth`.
                const Node* fn = nullptr;
                // The declared return type the result converts to; none
                // for a lambda that deduces it.
                const Node* ret_type = nullptr;
                Scope* body_scope = nullptr;
                std::vector<std::pair<const Node*, FoldedValue>> captured;
                // #2711 — `([] { return 3; })()`: the parenthesized callee
                // names the same function or closure.
                // So do `(&f)(2)` and `(*f)(2)`.
                while ((callee->kind == NodeKind::ParenExpr
                        || (callee->kind == NodeKind::UnaryOp && (callee->punct_id == PunctuatorId::Amp
                                                                  || callee->punct_id == PunctuatorId::Star)))
                       && callee->children.size() == 1 && callee->children[0])
                    callee = callee->children[0].get();
                // A requires-clause is read before its names are bound: `l(sizeof(T))`, `plus(1)`.
                NodePtr pinned;
                if (const Declaration* named = nullptr; ctx.symbols && callee->kind == NodeKind::NameRef && !callee->resolved_decl
                    && !callee->is_dependent && !too_deep(depth) && !(ctx.params && frame_value(*ctx.params, *callee))
                    && callee_is_object(*ctx.symbols, *callee, written_in(ctx), &named) && named) {
                    pinned = deep_copy(*callee);
                    pinned->resolved_decl = const_cast<Declaration*>(named);
                    callee = pinned.get();
                }
                // `fp(21)` with `constexpr int (*fp)(int) = twice;`
                if (const Node* const init = constant_function_pointer(*callee)) callee = init;
                // `l(2)` with `constexpr auto l = [](int x) { … };`
                if (const Node* const init = auto_constant_initializer(*callee);
                    init && init->kind == NodeKind::LambdaExpr) callee = init;
                // The same with captures, `constexpr` or not.
                bool constant_closure = true;
                if (const Declaration* const v = variable_of_called_closure(*callee);
                    v && v->ast_node && v->ast_node->kind == NodeKind::VarDecl) {
                    const Node* const init = ast_helpers::child_at(*v->ast_node, 2);
                    const Node* const captures = init && init->kind == NodeKind::LambdaExpr
                        ? ast_helpers::child_at(*init, 0) : nullptr;
                    if (captures && !captures->children.empty()) {
                        callee = init;
                        constant_closure = v->is_constexpr;
                    }
                }
                if (callee->kind == NodeKind::LambdaExpr) {
                    // #2945 — an immediately-invoked lambda with no
                    // capture (`noexcept([] { return true; }())`): its
                    // call operator is constexpr when it satisfies the
                    // requirements ([expr.prim.lambda.closure]/5), and
                    // its body is run like a constexpr function's.
                    if (too_deep(depth)
                        || args.kind != NodeKind::ArgList || callee->children.empty()
                        || !callee->children[0]
                        || !captured_values(*callee, constant_closure, depth, ctx, captured)) return {};
                    fn = callee;
                    if (!captured.empty() && is_generic_lambda(*callee)) return {};
                    // `[](auto x) { … }(3)`: the call operator that the overload resolution made for `int`.
                    const Declaration* const made = expr.resolved_decl;
                    if (made && !made->is_template && is_call_operator_of_a_stateless_closure(*made)
                        && made->ast_node && made->ast_node->kind == NodeKind::FuncDef) {
                        fn = made->ast_node;
                        body_scope = made->introduced_scope;
                        ret_type = fn->children.empty() ? nullptr : fn->children[0].get();
                        if (ret_type && ast_helpers::is_auto_builtin(*ret_type)) ret_type = nullptr;
                    } else {
                        // In a requires-clause nothing has made it: `gen(T{})` with `[](auto n) { return sizeof(n); }`.
                        if (is_generic_lambda(*callee) && ctx.selected_definition) {
                            const SelectedDefinition def = (*ctx.selected_definition)(expr, ctx.call_scope);
                            if (def.tree && !def.tree->children.empty() && def.tree->children[0]) {
                                std::vector<const Node*> arg_nodes;
                                for (const auto& a : args.children) arg_nodes.push_back(a.get());
                                const Node* const ret = def.tree->children[0].get();
                                return eval_function_body(def.tree.get(), ast_helpers::is_auto_builtin(*ret) ? nullptr : ret, arg_nodes,
                                                          depth, ctx, nullptr, def.scopes.front().get());
                            }
                        }
                        ret_type = return_type_of_lambda(*fn);
                    }
                    if (ret_type && !nttp_param_builtin(*ret_type)) return {};
                } else {
                    const Declaration* d = callee->resolved_decl;
                    // #3139 — a qualified callee (`std::__ratio_gcd(N, D)`)
                    // carries its pin on the last component.
                    if (!d && callee->kind == NodeKind::QualifiedName
                        && !callee->children.empty() && callee->children.back())
                        d = callee->children.back()->resolved_decl;
                    // #2711 — a constexpr MEMBER function called on a
                    // constant aggregate (`constexpr L lv{3}; lv.size()`):
                    // its body reads the object's members. Only `.` on an
                    // object `constant_subobject` proves, and only a
                    // non-static member function defined in its class.
                    std::vector<const Node*> arg_nodes;
                    for (const auto& a : args.children) arg_nodes.push_back(a.get());
                    if (std::find(arg_nodes.begin(), arg_nodes.end(), nullptr) != arg_nodes.end()) return {};
                    if (callee->kind == NodeKind::MemberAccess) {
                        if (callee->children.size() != 2 || !callee->children[0] || !callee->children[1]
                            || args.kind != NodeKind::ArgList) return {};
                        const Node& x = *callee->children[0];
                        FoldedValue object;
                        if (callee->punct_id == PunctuatorId::Arrow) {
                            if (ast_helpers::peel_parens(&x)->kind == NodeKind::ThisExpr) {
                                if (!this_object(ctx)) return {};
                                object = *ctx.self;
                            } else {
                                object = object_value(pointee(eval(x, depth + 1, ctx), depth, ctx));
                                if (object.kind == FoldedValue::None) return {};
                            }
                        } else {
                            object = eval(x, depth + 1, ctx);
                        }
                        const Node* const name = callee->children[1].get();
                        d = name->resolved_decl;
                        // #3339 — a constraint is read before its member
                        // names are pinned: the one function of that name.
                        if (!d && name->kind == NodeKind::NameRef) {
                            const Declaration* cls = object.kind == FoldedValue::Object ? plain_class_of(object.held->object.type) : nullptr;
                            const auto* named = cls && cls->introduced_scope
                                ? cls->introduced_scope->find_direct(name->text)
                                : nullptr;
                            if (named && named->size() == 1) d = named->front();
                        }
                        // `x.f(1)` with a data member `f`.
                        if (d && d->kind == DeclKind::Variable)
                            return eval_member_call(*callee, "operator()", arg_nodes, depth, ctx);
                        // Of several functions with the name, the one that the arguments select.
                        if (expr.resolved_decl && expr.resolved_decl->kind == DeclKind::Function) {
                            d = expr.resolved_decl;
                        } else if (d && d->kind == DeclKind::Function && d->owning_scope) {
                            const auto* const named = d->owning_scope->find_direct(d->name);
                            const auto takes = [&](const Declaration* f) {
                                return f && f->kind == DeclKind::Function && f->ast_node
                                    && arity_admits(*f->ast_node, args.children.size());
                            };
                            const auto of_arity = named ? std::count_if(named->begin(), named->end(), takes) : 0;
                            if (of_arity == 1) {
                                d = *std::find_if(named->begin(), named->end(), takes);
                            } else if (of_arity > 1) {
                                if (!ctx.selected_definition) return {};
                                d = nullptr;
                            }
                        }
                        SelectedDefinition def;
                        if (!d || d->is_template) {
                            if (!ctx.selected_definition || too_deep(depth)) return {};
                            def = (*ctx.selected_definition)(expr, ctx.call_scope);
                            d = def.tree ? def.made_from : def.function;
                        }
                        return eval_member_function(d, x, object, name->kind == NodeKind::NameRef || name->kind == NodeKind::TemplateId,
                                                    arg_nodes, depth, ctx, expr, def.tree ? &def : nullptr);
                    }
                    // `sz(x)`, `Sz{}(x)` of an object of a class.
                    if (args.kind == NodeKind::ArgList && !too_deep(depth)
                        && (callee->kind == NodeKind::CallExpr || callee->kind == NodeKind::SubscriptExpr
                            || ((callee->kind == NodeKind::NameRef || callee->kind == NodeKind::QualifiedName)
                                && (!d || d->kind == DeclKind::Variable)))) {
                        const FoldedValue object = eval(*callee, depth + 1, ctx);
                        if (object.kind == FoldedValue::Object && !is_array(object.held->object)) {
                            const EvalCtx::Known known{callee, &object, ctx.known};
                            EvalCtx with = ctx;
                            with.known = &known;
                            return eval_member_call(*callee, "operator()", arg_nodes, depth, with);
                        }
                    }
                    if (ctx.selected_definition && !too_deep(depth)
                        && args.kind == NodeKind::ArgList
                        // (A name can be bound to the member of the template: the instance has its own.)
                        && (d ? d->is_template || d->kind == DeclKind::Variable
                                    || (ctx.call_scope && scope_inside_template(d->owning_scope))
                              : callee->kind == NodeKind::TemplateId
                                    || callee->kind == NodeKind::NameRef
                                    || callee->kind == NodeKind::QualifiedName)) {
                        const SelectedDefinition def =
                            (*ctx.selected_definition)(expr, ctx.call_scope);
                        if (def.tree && !def.tree->children.empty() && def.tree->children[0]) {
                            // (That of a member, asked without its object, reads nothing of it.)
                            const long left = g_calls_left_to_the_backend;
                            const FoldedValue value = eval_function_body(def.tree.get(), def.tree->children[0].get(),
                                                                         arg_nodes, depth, ctx, nullptr,
                                                                         def.scopes.front().get());
                            if (value.kind != FoldedValue::None || !def.instance || left != g_calls_left_to_the_backend)
                                return value;
                            return value_from_the_backend([&] {
                                const Declaration* const made = def.instance();
                                return made ? made->ast_node.get() : nullptr;
                            }, arg_nodes, depth, ctx);
                        }
                        d = def.function;
                    }
                    // `f()` in a member function is `this->f()`.
                    if (d && callee->kind == NodeKind::NameRef && this_object(ctx) && d->kind == DeclKind::Function && !d->is_template
                        && !d->is_static_member && d->owning_scope && scope_pred::is_class(d->owning_scope)) {
                        // (`this` may point to a base of the object, whose overrider is a member of more.)
                        const Declaration* const f = may_be_virtual(*d) ? final_overrider(*d, ctx.this_class) : d;
                        const ConstantSubobject& in = *this_object(ctx);
                        if (f && base_subobject(in.complete ? *in.complete : in, class_with_member(*f)).init) {
                            Node self;
                            self.kind = NodeKind::ThisExpr;
                            return eval_member_function(f, self, *ctx.self, /*may_override=*/false, arg_nodes, depth, ctx, expr);
                        }
                    }
                    if (d && callee->kind == NodeKind::NameRef && may_be_virtual(*d))
                        d = final_overrider(*d, ctx.this_class);
                    const bool closure = d && is_call_operator_of_a_stateless_closure(*d);
                    if (!d || (!d->is_constexpr && !d->is_consteval && !closure) || d->is_template
                        || !d->ast_node || too_deep(depth)
                        || args.kind != NodeKind::ArgList) return {};
                    fn = d->ast_node;
                    if (fn->kind != NodeKind::FuncDef) return {};
                    body_scope = d->introduced_scope;
                    ret_type = fn->children.empty() ? nullptr : fn->children[0].get();
                    if (!ret_type) return {};
                    if (closure && ast_helpers::is_auto_builtin(*ret_type)) ret_type = nullptr;
                }
                std::vector<const Node*> arg_nodes;
                for (const auto& a : args.children) arg_nodes.push_back(a.get());
                const bool plain = callee->kind != NodeKind::LambdaExpr && captured.empty();
                const long left = g_calls_left_to_the_backend;
                const FoldedValue value =
                    eval_function_body(fn, ret_type, arg_nodes, depth, ctx, nullptr, body_scope,
                                       callee->kind == NodeKind::NameRef ? ctx.this_class : nullptr, std::move(captured));
                if (value.kind != FoldedValue::None || !plain || left != g_calls_left_to_the_backend) return value;
                return value_from_the_backend([&] { return fn; }, arg_nodes, depth, ctx);
            }
            if (args.kind != NodeKind::ArgList
                && args.kind != NodeKind::InitList) {
                return {};
            }
            if (args.children.empty()) {
                return cast_to_builtin(ti, callee, int_of(ti, 0, IntKind::Int));
            }
            if (args.children.size() != 1 || !args.children[0]) return {};
            const FoldedValue operand = eval(*args.children[0], depth, ctx);
            if (operand.kind == FoldedValue::None) return pointer_operand_as_bool(ti, callee, *args.children[0]);
            return cast_to_builtin(ti, callee, operand);
        }
        case NodeKind::IntegerLit: {
            // [lex.icon]/3 — the ONE literal-typing rule. A user-defined
            // literal is a CALL ([lex.ext]/2), never its spelled value.
            const std::optional<IntKind> k = integer_literal_kind_of(expr, ti);
            if (!k) return {};
            // The folder carries promoted types (a stamped `short` / `char`
            // literal is an `int` the moment it takes part in arithmetic).
            return int_of(ti, convert_to_int_kind(expr.int_value, *k, ti),
                          promoted_int_kind(*k, ti));
        }
        case NodeKind::CharLit:
            return eval_char_literal(ti, expr);
        case NodeKind::BoolLit:
            return {FoldedValue::Bool, 0,
                    expr.keyword_id == KeywordId::True};
        case NodeKind::ParenExpr:
            return expr.children.empty() ? FoldedValue{}
                                          : eval(*expr.children[0], depth, ctx);
        case NodeKind::BinaryOp: {
            if (expr.children.size() != 2) return {};
            // #1683 — below an operator the resolver pinned (the
            // category's `operator<(strong_ordering, int)` friend) the
            // root scope is reachable: hand it to the operands so a
            // built-in `<=>` among them can read the category class.
            EvalCtx sub = ctx;
            if (!sub.root && expr.resolved_decl
                && expr.resolved_decl->kind == DeclKind::Function) {
                const Scope* s = expr.resolved_decl->owning_scope;
                while (s && s->parent) s = s->parent;
                sub.root = s;
            }
            const bool logical = expr.punct_id == PunctuatorId::LogicalAnd || expr.punct_id == PunctuatorId::LogicalOr;
            const auto operand = logical ? eval_condition : eval;
            const FoldedValue l = operand(*expr.children[0], depth, sub);
            const FoldedValue r = operand(*expr.children[1], depth, sub);
            // #1840 — an operator the resolver pinned to an operator
            // function is a call of it ([over.match.oper]/2), not the
            // built-in. A category comparison (#1683, an `Ordering`
            // operand) keeps its own leg below.
            // When the folder cannot prove the call, or cannot evaluate
            // it, the built-in below answers, as before #1840.
            const EvalCtx::Known known_left{expr.children[0].get(), &l, ctx.known};
            const EvalCtx::Known known_right{expr.children[1].get(), &r, &known_left};
            EvalCtx with = ctx;
            if (!logical) with.known = &known_right;
            UnprovenOperator unproven;
            if (l.kind != FoldedValue::Ordering && r.kind != FoldedValue::Ordering) {
                if (const Declaration* f = provable_user_operator(expr, ctx.enum_decl, 0)) {
                    const FoldedValue v = eval_operator_call(*f, expr, depth, with);
                    if (v.kind != FoldedValue::None) return v;
                } else if (const FoldedValue v = eval_unproven_operator(expr, depth, with, unproven);
                           v.kind != FoldedValue::None) {
                    return v;
                }
            }
            const auto built_in = [&]() -> FoldedValue {
            if (expr.punct_id == PunctuatorId::Spaceship) {
                // [expr.spaceship]/5: integral (or unscoped-enum,
                // already an Int here) operands yield
                // `std::strong_ordering`; the folder has no floating
                // or pointer constants, so partial_ordering never
                // arises. Bool operands compare as integers.
                auto as_int = [](const FoldedValue& v, FoldedValue& out) {
                    if (v.kind == FoldedValue::Int) { out = v; return true; }
                    if (v.kind == FoldedValue::Bool) {
                        out = bool_as_int(v.bool_val);
                        return true;
                    }
                    return false;
                };
                FoldedValue a, b;
                // A `<=>` the resolver pinned to a user operator (an
                // `operator<=>(E, E)` for an enumeration) is a call,
                // not the built-in: never folded here.
                if (expr.resolved_decl || !sub.root || !as_int(l, a)
                    || !as_int(r, b)) {
                    return {};
                }
                // #1839 — both operands in their COMMON type
                // ([expr.spaceship]/4 applies the usual arithmetic
                // conversions), so `~0u <=> 1u` is greater and
                // `-1 <=> 1u` greater too (the -1 converts to
                // 4294967295). This retires #1683 r2's decline of every
                // operand not provably signed: the folder now has the
                // unsigned model it lacked.
                const IntKind t = common_type(ti, a.ity, b.ity);
                const std::int64_t x = normalise_to(ti, a.int_val, t);
                const std::int64_t y = normalise_to(ti, b.int_val, t);
                int ord = 0;
                if (ity_unsigned(ti, t)) {
                    const auto ux = static_cast<std::uint64_t>(x);
                    const auto uy = static_cast<std::uint64_t>(y);
                    ord = ux < uy ? -1 : (ux > uy ? 1 : 0);
                } else {
                    ord = x < y ? -1 : (x > y ? 1 : 0);
                }
                return category_constant(ti, 
                    sub.root, "strong_ordering",
                    ord < 0 ? "less" : (ord > 0 ? "greater" : "equal"));
            }
            // #2578 — a built-in comparison of floating operands
            // (`0.5 < 1.0`); a pinned operator is a call, not folded here.
            const auto number_or_pointer = [](const FoldedValue& v) {
                return v.kind == FoldedValue::Real || v.kind == FoldedValue::Address
                    || (v.kind == FoldedValue::Object && is_array(v.held->object)); };
            if (!expr.resolved_decl && !logical && (number_or_pointer(l) || number_or_pointer(r))) {
                FoldedValue a = l, b = r;
                if ((a.kind == FoldedValue::None || b.kind == FoldedValue::None) && ctx.leg != EnumLeg::Any) {
                    EvalCtx any = sub;   // beside a floating number an enumerator is one
                    any.leg = EnumLeg::Any;
                    FoldedValue& unknown = a.kind == FoldedValue::None ? a : b;
                    unknown = eval(*expr.children[a.kind == FoldedValue::None ? 0 : 1], depth, any);
                }
                if (a.kind != FoldedValue::None && b.kind != FoldedValue::None)
                    if (const FoldedValue v = built_in_operation(expr.punct_id, a, b, depth, ctx); v.kind != FoldedValue::None) return v;
            }
            if (l.kind == FoldedValue::None || r.kind == FoldedValue::None || l.kind > FoldedValue::Ordering || r.kind > FoldedValue::Ordering) {
                const FoldedValue v = eval_class_operator(expr, depth, with);
                if (v.kind != FoldedValue::None || expr.resolved_decl) return v;
                const bool equal = expr.punct_id == PunctuatorId::Equal;
                if (!equal && expr.punct_id != PunctuatorId::NotEqual) return v;
                const auto same = canonical::equal_pointer_constants(*expr.children[0], *expr.children[1], ti);
                return same ? FoldedValue{FoldedValue::Bool, 0, *same == equal} : v;
            }
            return eval_binary(ti, expr, l, r);
            };
            const FoldedValue v = built_in();
            return v.kind != FoldedValue::None && may_call_unseen_operator(unproven, expr, ctx) ? FoldedValue{} : v;
        }
        case NodeKind::UnaryOp: {
            if (expr.children.empty()) return {};
            UnprovenOperator unproven;
            const auto unless_unseen = [&](FoldedValue v) {
                return v.kind != FoldedValue::None && may_call_unseen_operator(unproven, expr, ctx) ? FoldedValue{} : v;
            };
            // #1840 — `-e` pinned to a user `operator-(E)` is a call.
            if (const Declaration* f = provable_user_operator(expr, ctx.enum_decl, 0)) {
                const FoldedValue v = eval_operator_call(*f, expr, depth, ctx);
                if (v.kind != FoldedValue::None) return v;
            } else if (const FoldedValue v = eval_unproven_operator(expr, depth, ctx, unproven);
                       v.kind != FoldedValue::None) {
                return v;
            }
            const Node& operand = *expr.children[0];
            if (!expr.resolved_decl && expr.punct_id == PunctuatorId::Amp) {
                const NodePtr at = designator_of(operand, depth, ctx);
                if (!at) return {};
                if (at->kind == NodeKind::SubscriptExpr) {   // `&a[1]` is `a + 1`
                    const FoldedValue array = eval(*at->children[0], depth + 1, outside(ctx));
                    return array.kind == FoldedValue::Object ? address_of(deep_copy(*at->children[0]), array.held->object, at->children[1]->int_value)
                                                             : FoldedValue{};
                }
                return address_of(deep_copy(*at), constant_subobject(*at, depth + 1, outside(ctx)));
            }
            if (!expr.resolved_decl && expr.punct_id == PunctuatorId::Star)
                if (const ConstantSubobject o = constant_subobject(expr, depth, ctx); o.type && o.init) return value_of(o, expr, depth, ctx);
            const FoldedValue v = (expr.punct_id == PunctuatorId::LogicalNot ? eval_condition : eval)(operand, depth, ctx);
            if (v.kind == FoldedValue::Real && !expr.resolved_decl) {
                if (expr.punct_id == PunctuatorId::Minus) return real_negated(v);
                return expr.punct_id == PunctuatorId::Plus ? v : FoldedValue{};
            }
            if (v.kind != FoldedValue::None && v.kind != FoldedValue::Object && v.kind != FoldedValue::Address)
                return unless_unseen(eval_unary(ti, expr, v));
            const EvalCtx::Known known{expr.children[0].get(), &v, ctx.known};
            EvalCtx with = ctx;
            with.known = &known;
            return unless_unseen(eval_class_operator(expr, depth, with));
        }
        // `constexpr K kind = requires { typename V::m; } ? K::a : K::b;`, and the same with a concept-id.
        case NodeKind::RequiresExpr:
        case NodeKind::TemplateId: {
            if (!ctx.symbols || (expr.kind == NodeKind::TemplateId && !is_concept_id_node(expr, ctx.call_scope))
                || tree_has_dependent_name_ref(expr) || concept_arg_is_dependent(expr, *ctx.symbols)) return {};
            const semantics::NotingNoAtoms unnoted;   // the constraint that reads the constant is noted
            const ConstraintResult r = evaluate_constraint(expr, {}, {}, *ctx.symbols,
                                                           ctx.call_scope ? ctx.call_scope : &ctx.symbols->root());
            if (r.undecided || r.ill_formed) return {};
            return {FoldedValue::Bool, 0, r.satisfied};
        }
        case NodeKind::TernaryExpr: {
            // Only the SELECTED branch is evaluated, per [expr.const].
            // That is load-bearing rather than an optimisation: the
            // recursive-trait idiom `cond ? I : Next<I+1, …>::value`
            // terminates precisely because the unfoldable arm is the
            // one not taken.
            if (expr.children.size() != 3) return {};
            const FoldedValue c = eval_condition(*expr.children[0], depth, ctx);
            bool taken = false;
            if (c.kind == FoldedValue::Bool)      taken = c.bool_val;
            else if (c.kind == FoldedValue::Int)  taken = c.int_val != 0;
            else                                  return {};
            const FoldedValue v = eval(*expr.children[taken ? 1 : 2], depth, ctx);
            // #1839 — [expr.cond]/7: two integer arms convert to their
            // COMMON type, so `true ? -1 : 1u` is 4294967295. The other
            // arm's type is only knowable by folding it, which is done
            // at the two outermost levels alone (an enumerator list and a
            // named constant fold their initialiser at depth 1): deeper (depth >
            // 1) the recursive-trait idiom above would branch into every
            // not-taken arm of every level. An arm that does not fold
            // leaves the selected value's own type (the pre-#1839
            // reading) — a named residue.
            if ((v.kind == FoldedValue::Int || v.kind == FoldedValue::Bool) && depth <= 1) {
                const FoldedValue o =
                    eval(*expr.children[taken ? 2 : 1], depth + 1, ctx);
                if (o.kind == FoldedValue::Int) {   // `true ? true : 2` is the `int` 1
                    const FoldedValue mine = v.kind == FoldedValue::Bool ? bool_as_int(v.bool_val) : v;
                    return converted_to(ti, mine, common_type(ti, mine.ity, o.ity));
                }
                if (o.kind == FoldedValue::Real) return real_operation(PunctuatorId::Plus, v, real_operation(PunctuatorId::Minus, o, o, ti), ti);
            }
            return v;
        }
        case NodeKind::CommaExpr: {
            // #1802 — [expr.comma]/1: the left operands are evaluated and
            // discarded, the value and type are the right operand's. Each
            // left operand must itself be a constant ([expr.const]/5): one
            // that does not fold leaves the whole unknown. A comma the
            // resolver dispatched to a user `operator,` is a call (#782).
            if (expr.children.empty() || expr.resolved_decl) return {};
            // `(void)0` has no value and is a constant.
            ConstexprFrame no_variables;
            for (std::size_t i = 0; i + 1 < expr.children.size(); ++i) {
                if (!expr.children[i] || !run_for_effects(*expr.children[i], no_variables, depth, ctx)) return {};
            }
            return expr.children.back() ? eval(*expr.children.back(), depth, ctx)
                                        : FoldedValue{};
        }
        default:
            return {};
    }
}

NodePtr make_int_lit(const target::TargetInfo& ti, std::int64_t v, const Node& src,
                     IntKind t = IntKind::Int) {
    auto n = std::make_unique<Node>();
    n->kind = NodeKind::IntegerLit;
    n->int_value = v;
    // #1839 — the folded value's type as the literal's suffix, so the
    // IR (lower_expr.cpp) and a later re-fold read the type the value
    // HAS: `~0u` is an `unsigned int`, `sizeof(int) * 2` an `unsigned
    // long`, an `intmax_t` product a `long`. w11-r2: the `l` bit is
    // stamped too — round 1 left it off because it hung std/chrono;
    // the hang was specialize.cpp's argument reduction re-folding a
    // suffixed literal into an identical one (fixed there).
    // T2: the suffix that names exactly `t` (`stamp_int_literal_kind`).
    stamp_int_literal_kind(*n, t);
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

}  // namespace

std::int64_t sizeof_of_type_ast(const Node& t, const target::TargetInfo& ti) {
    return builtin_sizeof(t, ti);
}

bool operator_may_call_user_function(const Node& expr) {
    if ((expr.kind != NodeKind::BinaryOp && expr.kind != NodeKind::UnaryOp)) return false;
    return provable_user_operator(expr, nullptr, 0) != nullptr;
}

// Do constants of an enumeration meet a function of the program in the operator expression `e`, wherever
// it is declared? `defined`: the enumeration whose list `e` is written in.
static bool some_function_takes_the_constants(const Node& e, const Node* defined, const SymbolTable& st) {
    if ((e.kind != NodeKind::BinaryOp && e.kind != NodeKind::UnaryOp) || e.resolved_decl || e.children.empty()) return false;
    std::vector<OperandShape> ops;
    for (const auto& c : e.children) {
        ops.push_back(operand_shape(c.get(), defined, 1));
        if (ops.back().kind == OperandShape::Unknown) return false;
    }
    if (std::none_of(ops.begin(), ops.end(), [](const OperandShape& o) { return o.kind == OperandShape::Enum; })) return false;
    const auto& named = st.operators_named("operator" + std::string(punct_spelling(e.punct_id)));
    return std::any_of(named.begin(), named.end(), [&](const Declaration* f) {
        return provably_viable(*f, e, ops, /*later_too=*/true) || takes_operands(*f, ops); });
}

static void settle_operators_of_enumerations(NodePtr& slot, SymbolTable& st, Scope* at, const Node* defined) {
    Node& n = *slot;
    if (Scope* const own = st.scope_for(&n)) at = own;
    if (n.kind == NodeKind::EnumDecl) defined = &n;
    for (auto& c : n.children)
        if (c) settle_operators_of_enumerations(c, st, at, defined);
    if (!some_function_takes_the_constants(n, defined, st)) return;
    const SelectedDefinition meant = constexpr_definition_of_call(st, n, at);
    if (meant.function) n.resolved_decl = const_cast<Declaration*>(meant.function);
    if (!meant.built_in) return;
    if (NodePtr value = try_fold_constant(n, st, at, /*enumerators=*/true)) slot = std::move(value);
}

void settle_operators_of_enumerations(Node& root, SymbolTable& st) {
    for (auto& c : root.children)
        if (c) settle_operators_of_enumerations(c, st, &st.root(), nullptr);
}

bool written_within(const Node& n, const Node& tree) {
    const auto last = [](const auto& self, const Node& t) -> std::uint32_t {
        std::uint32_t at = t.tu_order;
        for (const auto& c : t.children)
            if (c) at = std::max(at, self(self, *c));
        return at;
    };
    return !n.tu_order || (n.tu_order >= tree.tu_order && n.tu_order <= last(last, tree));
}

bool holds_unproven_operator(const Node& tree, const Node& written, const target::TargetInfo& ti, SymbolTable* st) {
    if ((tree.kind == NodeKind::BinaryOp || tree.kind == NodeKind::UnaryOp) && !tree.resolved_decl
        && written_within(tree, written) && !provable_user_operator(tree, nullptr, 0)) {
        EvalCtx ctx(ti);
        const SelectedDefinitionQuery calls = [st](const Node& call, Scope* from) {
            return constexpr_definition_of_call(*st, call, from);
        };
        if (st) ctx.selected_definition = &calls;
        ctx.symbols = st;
        ctx.substituted = true;
        UnprovenOperator op;
        if (eval_unproven_operator(tree, 0, ctx, op).kind != FoldedValue::None
            || may_call_unseen_operator(op, tree, ctx)) return true;
    }
    return std::any_of(tree.children.begin(), tree.children.end(),
                       [&](const NodePtr& c) { return c && holds_unproven_operator(*c, written, ti, st); });
}

static NodePtr fold_to_literal(const Node& expr, const EvalCtx& ctx) {
    const FoldedValue v = eval(expr, 0, ctx);
    if (v.kind == FoldedValue::Int) {
        return make_int_lit(*ctx.ti, v.int_val, expr, v.ity);
    }
    if (v.kind == FoldedValue::Bool) return make_bool_lit(v.bool_val, expr);
    return nullptr;
}

NodePtr try_fold_constant(const Node& expr, const target::TargetInfo& ti) {
    return fold_to_literal(expr, EvalCtx(ti));
}

NodePtr try_fold_constant(const Node& expr, SymbolTable& st, const Scope* scope, bool enumerators) {
    const SizeofQuery sizes = [&st, scope](const Node& query) {
        return ast_sizeof_query(query, st, scope);
    };
    const SelectedDefinitionQuery calls = [&st](const Node& call, Scope* from) {
        return constexpr_definition_of_call(st, call, from);
    };
    EvalCtx ctx(st.target_info());
    ctx.sizeof_query = &sizes;
    ctx.selected_definition = &calls;
    ctx.symbols = &st;
    ctx.call_scope = const_cast<Scope*>(scope);
    if (enumerators) ctx.leg = EnumLeg::Any;
    return fold_to_literal(expr, ctx);
}

static std::optional<std::int64_t> value_for_parameter(const Node& arg, EvalCtx ctx) {
    ctx.leg = EnumLeg::Any;
    const FoldedValue v = eval(arg, 0, ctx);
    if (v.kind == FoldedValue::Int) return v.int_val;
    if (v.kind == FoldedValue::Bool) return v.bool_val ? 1 : 0;
    return std::nullopt;
}

std::optional<std::int64_t> nttp_value(const Node& arg, const target::TargetInfo& ti,
                                       const SizeofQuery& sizeof_query) {
    EvalCtx ctx(ti);
    ctx.sizeof_query = &sizeof_query;
    return value_for_parameter(arg, ctx);
}

void fold_array_bounds(Node& type, const target::TargetInfo& ti) {
    for (const auto& c : type.children)
        if (c) fold_array_bounds(*c, ti);
    if (type.kind != NodeKind::ArrayType || type.children.size() < 2 || !type.children[1]
        || type.children[1]->kind == NodeKind::IntegerLit
        || tree_has_dependent_name_ref(*type.children[1])) return;
    EvalCtx ctx(ti);
    ctx.substituted = true;
    if (const auto v = value_for_parameter(*type.children[1], ctx); v && *v > 0) {
        auto lit = std::make_unique<Node>();
        lit->kind = NodeKind::IntegerLit;
        lit->int_value = *v;
        lit->start_loc = type.children[1]->start_loc;
        lit->end_loc = type.children[1]->end_loc;
        type.children[1] = std::move(lit);
    }
}

std::optional<target::IntKind> integral_type_kind(const Node& type) {
    const Node* const builtin = nttp_param_builtin(type);
    return builtin ? int_kind_of(*builtin) : std::nullopt;
}

std::optional<target::IntKind> nttp_parameter_int_kind(const Node& param) {
    if (param.kind != NodeKind::TemplateNonTypeParam || param.children.empty()
        || !param.children[0]) return std::nullopt;
    return integral_type_kind(*param.children[0]);
}

NttpIdentity nttp_identity_of_param(const Node& param) {
    if (param.kind != NodeKind::TemplateNonTypeParam
        || param.children.empty() || !param.children[0]) {
        return NttpIdentity::Structural;
    }
    const Node* t = param.children[0].get();
    for (int hop = 0; t && hop < kArgReductionBackstop; ++hop) {
        t = ast_helpers::peel_cv(t);
        if (!t) break;
        if (t->kind == NodeKind::BuiltinType) {
            switch (t->keyword_id) {
                case KeywordId::Auto:
                    return NttpIdentity::TypedValue;
                case KeywordId::Bool:
                case KeywordId::Char:
                case KeywordId::Char8T:
                case KeywordId::Char16T:
                case KeywordId::Char32T:
                case KeywordId::WCharT:
                case KeywordId::Short:
                case KeywordId::Int:
                case KeywordId::Long:
                case KeywordId::Int128:
                    return NttpIdentity::Value;
                default:
                    return NttpIdentity::Structural;
            }
        }
        if (t->kind == NodeKind::ConstrainedAutoType) {
            return NttpIdentity::TypedValue;
        }
        if (t->kind == NodeKind::DecltypeExpr) {
            // `decltype(auto)` is a placeholder; any other decltype is
            // not classified here.
            const Node* in = t->children.empty() ? nullptr
                                                 : t->children[0].get();
            return (in && in->kind == NodeKind::BuiltinType
                    && in->keyword_id == KeywordId::Auto)
                       ? NttpIdentity::TypedValue
                       : NttpIdentity::Structural;
        }
        if (t->is_dependent) return NttpIdentity::Structural;
        const Declaration* d = t->resolved_decl;
        if (!d && t->kind == NodeKind::QualifiedName && !t->children.empty()
            && t->children.back()) {
            d = t->children.back()->resolved_decl;
        }
        if (!d || !d->ast_node) return NttpIdentity::Structural;
        if (d->ast_node->kind == NodeKind::EnumDecl) {
            return NttpIdentity::Value;
        }
        t = ast_helpers::alias_target_of(*d->ast_node);   // typedef / using
    }
    return NttpIdentity::Structural;
}

NttpIdentity nttp_identity_of_argument(const Node& param, const Node& arg) {
    const NttpIdentity identity = nttp_identity_of_param(param);
    if (identity != NttpIdentity::TypedValue || param.children.empty()
        || !param.children[0]) return identity;
    const Node* type = ast_helpers::peel_cv(param.children[0].get());
    // An unparenthesized id-expression uses its declared type under
    // decltype; every other lvalue expression deduces an lvalue reference.
    if (type && type->kind == NodeKind::DecltypeExpr
        && arg.kind != NodeKind::NameRef && arg.kind != NodeKind::QualifiedName
        && value_category::is_lvalue_expr_shape(arg)) {
        return NttpIdentity::Structural;
    }
    return identity;
}

std::optional<NttpLiteralType> nttp_literal_type(const Node& arg,
                                                 const target::TargetInfo& ti) {
    auto typed = [](IntKind k) -> std::optional<NttpLiteralType> {
        return NttpLiteralType{3, static_cast<std::uint32_t>(k)};
    };
    switch (arg.kind) {
        case NodeKind::BoolLit:
            return typed(IntKind::Bool);
        case NodeKind::CharLit:
            return typed(character_literal_kind_of(arg));
        case NodeKind::IntegerLit: {
            const auto k = integer_literal_kind_of(arg, ti);
            return k ? typed(*k) : std::nullopt;
        }
        case NodeKind::ParenExpr:
            if (!arg.children.empty() && arg.children[0]) {
                return nttp_literal_type(*arg.children[0], ti);
            }
            return std::nullopt;
        case NodeKind::CastExpr:
        case NodeKind::NamedCast:
        case NodeKind::CallExpr: {
            if (arg.kind == NodeKind::NamedCast
                && arg.keyword_id != KeywordId::StaticCast) return std::nullopt;
            const Node* t = arg.children.empty() ? nullptr
                                                : arg.children[0].get();
            // #3143 — a cast to an enumeration has the enumeration's type.
            if (t && arg.children.size() == 2) {
                if (const Declaration* e = enumeration_type_decl_named(*t)) {
                    // r4 — only where the enumerator form provably keys
                    // the same way (`enumeration_value_keyable`).
                    if (!enumeration_value_keyable(*e)) return std::nullopt;
                    return NttpLiteralType{4, 0, e};
                }
            }
            t = t ? nttp_param_builtin(*t) : nullptr;
            if (!t) return std::nullopt;
            const std::optional<IntKind> k = int_kind_of(*t);
            return k ? typed(*k) : std::nullopt;
        }
        case NodeKind::NameRef:
        case NodeKind::QualifiedName: {
            // #3143 — an enumerator has its enumeration's type
            // ([dcl.enum]/5). An unnamed enumeration has no type to
            // name: its enumerators are read as before.
            // `enumerator_decl`: a pinned one, or one reached through
            // the enumeration's alias (#3143 r3).
            const Declaration* d = enumerator_decl(arg);
            if (d && d->enum_type_decl) {
                if (!enumeration_value_keyable(*d->enum_type_decl)) {
                    return std::nullopt;   // r4 — as above
                }
                return NttpLiteralType{4, 0, d->enum_type_decl};
            }
            if (const Declaration* e = enumeration_of_constant(arg, ti)) {
                if (!enumeration_value_keyable(*e)) return std::nullopt;
                return NttpLiteralType{4, 0, e};
            }
            const Node* t = integral_object_type(arg);
            if (const Node* init = t ? nullptr : auto_constant_initializer(arg)) {
                const auto type = nttp_literal_type(*init, ti);
                const auto returned = type ? std::nullopt : call_result_kind(*init, EvalCtx(ti));
                return returned ? typed(*returned) : type && type->category == 3 ? type : std::nullopt;
            }
            if (!t) return std::nullopt;
            const std::optional<IntKind> k = int_kind_of(*t);
            return k ? typed(*k) : std::nullopt;
        }
        case NodeKind::CommaExpr:
            return arg.resolved_decl || arg.children.empty() || !arg.children.back() ? std::nullopt
                : nttp_literal_type(*arg.children.back(), ti);
        case NodeKind::TernaryExpr: {   // the common type of the arms ([expr.cond]/7)
            if (arg.children.size() != 3 || !arg.children[1] || !arg.children[2]) return std::nullopt;
            const auto a = nttp_literal_type(*arg.children[1], ti);
            const auto b = nttp_literal_type(*arg.children[2], ti);
            if (!a || !b || a->category != b->category) return std::nullopt;
            if (*a == *b) return a;
            if (a->category != 3) return std::nullopt;
            return typed(usual_arithmetic_int_kind(static_cast<IntKind>(a->detail), static_cast<IntKind>(b->detail), ti));
        }
        case NodeKind::UnaryOp:
        case NodeKind::BinaryOp:
        case NodeKind::SizeofExpr:
        case NodeKind::SizeofType: {
            EvalCtx ctx(ti);
            const FoldedValue v = eval(arg, 0, ctx);
            if (v.kind == FoldedValue::Bool) return typed(IntKind::Bool);
            if (v.kind == FoldedValue::Int) return typed(v.ity);
            return std::nullopt;
        }
        default:
            return std::nullopt;
    }
}

bool is_template_arg_literal(const Node& arg) {
    return arg.kind == NodeKind::IntegerLit
        || arg.kind == NodeKind::BoolLit
        || arg.kind == NodeKind::CharLit
        || arg.kind == NodeKind::FloatLit;
}

namespace {
// `P(sz<char>())` and `(P)sizeof(C)` as `P(1)` and `(P)4`: a cast to an
// enumeration stays a cast, and its operand becomes the value that needs the
// layout or a call, which a key does not ask for. Null when the cast has a
// value as written or none at all.
NodePtr enumeration_cast_of_value(const Node& arg, const EvalCtx& ctx) {
    const Node* cast = &arg;
    while (cast->kind == NodeKind::ParenExpr && cast->children.size() == 1 && cast->children[0])
        cast = cast->children[0].get();
    const auto type = nttp_literal_type(*cast, *ctx.ti);
    if (!type || type->category != 4
        || (cast->kind != NodeKind::CastExpr && cast->kind != NodeKind::NamedCast
            && cast->kind != NodeKind::CallExpr)
        || nttp_value(*cast, *ctx.ti)) return nullptr;
    const auto value = value_for_parameter(*cast, ctx);
    if (!value) return nullptr;
    NodePtr out = deep_copy(*cast);
    NodePtr* operand = &out->children[1];
    if (cast->kind == NodeKind::CallExpr) {
        if ((*operand)->children.size() != 1) return nullptr;
        operand = &(*operand)->children[0];
    }
    *operand = make_int_lit(*ctx.ti, *value, **operand);
    return out;
}

// wave d20 F13 — a constexpr variable of ENUMERATION type initialised
// by an enumerator (through other such variables): the enumerator, as a
// copy of the initializer that names it, or null. `constexpr Col g2 =
// green;` makes `Z<int, g2>` the template-id `Z<int, green>`
// ([temp.arg.nontype]/2: the converted constant expression's value) —
// the integral fold below gives up on an enumeration-typed object, so
// the argument used to stay the NAME `g2`: a key of its own (a decoy
// beside `Z<int, 1>`) and no `Z<T, green>` partial specialisation.
// `c ? E::a : E::b` is the arm a constant `c` takes.
NodePtr enum_variable_enumerator(const Node& arg, const EvalCtx& ctx) {
    const target::TargetInfo& ti = *ctx.ti;
    const Node* cur = &arg;
    for (int hop = 0; hop < 8 && cur; ++hop) {
        while (cur->kind == NodeKind::ParenExpr && cur->children.size() == 1
               && cur->children[0]) {
            cur = cur->children[0].get();
        }
        if (cur->kind == NodeKind::TernaryExpr && cur->children.size() == 3 && cur->children[0]) {
            const FoldedValue c = eval(*cur->children[0], 0, ctx);
            if (c.kind != FoldedValue::Int && c.kind != FoldedValue::Bool) return nullptr;
            const bool yes = c.kind == FoldedValue::Bool ? c.bool_val : c.int_val != 0;
            cur = cur->children[yes ? 1 : 2].get();
            continue;
        }
        // `constexpr E v = E{1};`: the cast, which keys as its value does.
        if (hop > 0 && cur->children.size() == 2 && cur->children[1]
            && (cur->kind == NodeKind::CastExpr || cur->kind == NodeKind::NamedCast
                || cur->kind == NodeKind::CallExpr)) {
            if (NodePtr cast = enumeration_cast_of_value(*cur, ctx)) return cast;
            const Node* operand = cur->children[1].get();
            if (cur->kind == NodeKind::CallExpr)
                operand = operand->children.size() == 1 ? operand->children[0].get() : nullptr;
            const auto type = nttp_literal_type(*cur, ti);
            if (!operand || operand->kind != NodeKind::IntegerLit || !type || type->category != 4)
                return nullptr;
            return deep_copy(*cur);
        }
        if (cur->kind != NodeKind::NameRef
            && cur->kind != NodeKind::QualifiedName) {
            return nullptr;
        }
        const Declaration* d = constant_name_decl(*cur);
        if (!d) return nullptr;
        if (d->kind == DeclKind::Enumerator) {
            if (hop == 0) return nullptr;
            // Only an enumerator with a namespace- or class-scope owner
            // path: one of a BLOCK-scope enumeration (or of a local
            // class) is spelled without its function owner (#1717), so
            // two functions' local `L::q` would share one key. Those
            // keep the variable's spelling, as before.
            for (const Scope* sc = d->owning_scope; sc; sc = sc->parent) {
                if (sc->kind == ScopeKind::Block
                    || sc->kind == ScopeKind::Function) {
                    return nullptr;
                }
            }
            if (!d->owning_scope) return nullptr;
            return deep_copy(*cur);
        }
        if (d->kind != DeclKind::Variable || !d->is_constexpr
            || !d->ast_node || d->ast_node->kind != NodeKind::VarDecl
            || d->ast_node->children.size() < 3
            || !d->ast_node->children[0] || !d->ast_node->children[2]) {
            return nullptr;
        }
        // Only an object of enumeration type: an `int` one already
        // folds to its value, and a reference names the object.
        const Node* ty = d->ast_node->children[0].get();
        while (ty && ty->kind == NodeKind::QualifiedType
               && ty->children.size() == 1) {
            ty = ty->children[0].get();
        }
        const bool deduced = ty && ast_helpers::is_auto_builtin(*ty);
        if (!ty || (!deduced && ty->kind != NodeKind::NameRef
                    && ty->kind != NodeKind::QualifiedName)) {
            return nullptr;
        }
        if (!deduced && !enumeration_type_decl_named(*ty)) return nullptr;
        cur = d->ast_node->children[2].get();
    }
    return nullptr;
}

// The integral type a call returns, read from the function it runs; none where
// that is not known.
// The lambda-expression whose closure the call `call` runs, in place or through the name of a
// constant: `[](int x) { … }(1)`, `l(1)`.
const Node* lambda_called(const Node& call) {
    const Node* callee = ast_helpers::peel_parens(ast_helpers::child_at(call, 0));
    if (!callee) return nullptr;
    if (callee->kind != NodeKind::LambdaExpr) callee = auto_constant_initializer(*callee);
    return callee && callee->kind == NodeKind::LambdaExpr ? callee : nullptr;
}

const Node* return_type_of_lambda(const Node& lambda) {
    bool after_params = false;
    for (const auto& child : lambda.children) {
        if (!child) continue;
        if (child->kind == NodeKind::ParamList) { after_params = true; continue; }
        if (child->kind == NodeKind::Block) break;
        if (after_params && child->kind != NodeKind::NoexceptSpec) return child.get();
    }
    return nullptr;
}

// The type deduced for the function `fn` whose body is one `return`: `eval` has the value of `x` or
// of a cast to `char` promoted. Nothing where it is not certain.
std::optional<IntKind> kind_of_returned_value(const Node& fn, const EvalCtx& ctx) {
    const Node* body = nullptr;
    const Node* params = nullptr;
    for (const auto& child : fn.children) {
        if (child && child->kind == NodeKind::Block) body = child.get();
        if (child && child->kind == NodeKind::ParamList) params = child.get();
    }
    const Node* const ret = body && body->children.size() == 1 ? body->children[0].get() : nullptr;
    const Node* const value = ret && ret->kind == NodeKind::ReturnStmt
        ? ast_helpers::peel_parens(ast_helpers::child_at(*ret, 0)) : nullptr;
    if (!value || !params) return std::nullopt;
    if (value->kind == NodeKind::NameRef)
        for (const auto& p : params->children) {
            const Node* const name = p ? ast_helpers::child_at(*p, 1) : nullptr;
            if (!name || name->text != value->text) continue;
            const Node* const type = nttp_param_builtin(*p->children[0]);
            return type ? int_kind_of(*type) : std::nullopt;
        }
    if (value->kind == NodeKind::CallExpr) return call_result_kind(*value, ctx);
    const auto type = nttp_literal_type(*value, *ctx.ti);
    return type && type->category == 3 ? std::optional<IntKind>(static_cast<IntKind>(type->detail)) : std::nullopt;
}

std::optional<IntKind> call_result_kind(const Node& expr, const EvalCtx& ctx) {
    const Node* call = &expr;
    while (call->kind == NodeKind::ParenExpr && call->children.size() == 1 && call->children[0])
        call = call->children[0].get();
    if (const Node* init = auto_constant_initializer(*call)) call = init;
    if (call->kind != NodeKind::CallExpr || call->children.empty() || !call->children[0])
        return std::nullopt;
    SelectedDefinition def;
    if (ctx.selected_definition) def = (*ctx.selected_definition)(*call, ctx.call_scope);
    const Declaration* f = def.function ? def.function : call->children[0]->resolved_decl;
    const Node* tree = def.tree ? def.tree.get()
        : f && f->kind == DeclKind::Function && !f->is_template ? f->ast_node.get() : nullptr;
    if (const Node* const lambda = lambda_called(*call)) tree = lambda;
    if (!tree || (tree->kind != NodeKind::FuncDef && tree->kind != NodeKind::LambdaExpr) || tree->children.empty()
        || !tree->children[0]) return std::nullopt;
    const Node* const written = tree->kind == NodeKind::FuncDef ? tree->children[0].get() : return_type_of_lambda(*tree);
    if (!written || ast_helpers::is_auto_builtin(*written)) return kind_of_returned_value(*tree, ctx);
    const Node* result = nttp_param_builtin(*written);
    return result ? int_kind_of(*result) : std::nullopt;
}

// Is the type of the initializer `init` of an `auto` object provably an integral
// one, and no enumeration?
bool integral_as_written(const Node& init, const EvalCtx& ctx) {
    switch (init.kind) {
        case NodeKind::UnaryOp:
        case NodeKind::BinaryOp:
        case NodeKind::SizeofExpr:
        case NodeKind::SizeofType:
            return true;   // `eval` has no value of another type for these
        default: {
            const auto type = nttp_literal_type(init, *ctx.ti);
            return type ? type->category == 3 : call_result_kind(init, ctx).has_value();
        }
    }
}

// `l(1)` with a constant `l`, before and after the call is resolved.
bool calls_a_named_closure(const Node& arg) {
    const Node* const call = ast_helpers::peel_parens(&arg);
    if (call->kind != NodeKind::CallExpr || call->children.empty() || !call->children[0]) return false;
    const Node& callee = *ast_helpers::peel_parens(call->children[0].get());
    return callee.kind != NodeKind::LambdaExpr
        && (lambda_called(*call)
            || (callee.resolved_decl && is_call_operator_of_a_stateless_closure(*callee.resolved_decl)));
}

NodePtr fold_template_arg_q(const Node& arg, const target::TargetInfo& ti,
                            const SizeofQuery* sizeof_query,
                            const SelectedDefinitionQuery* selected_definition = nullptr) {
    if (is_template_arg_literal(arg)) return nullptr;
    NodePtr folded;
    EvalCtx ctx(ti);
    ctx.sizeof_query = sizeof_query;
    ctx.selected_definition = selected_definition;
    if (sizeof_query) {
        const FoldedValue v = eval(arg, 0, ctx);
        if (v.kind == FoldedValue::Int) folded = make_int_lit(ti, v.int_val, arg, v.ity);
        else if (v.kind == FoldedValue::Bool) folded = make_bool_lit(v.bool_val, arg);
        if (!folded) {
            if (NodePtr cast = enumeration_cast_of_value(arg, ctx)) return cast;
        }
    } else {
        folded = try_fold_constant(arg, ti);
    }
    // #2605 — a floating constant expression is a FloatLit of its type.
    // Not an id-expression (`nt<vf>`, `nt<(vf)>`): a reference
    // parameter binds the object itself, and the parameter is unknown
    // here — the key speller and the body substitution, which know it,
    // read such a name's value for a value parameter.
    if (!folded) {
        const Node* bare = &arg;
        while (bare->kind == NodeKind::ParenExpr && bare->children.size() == 1
               && bare->children[0])
            bare = bare->children[0].get();
        if (bare->kind != NodeKind::NameRef && bare->kind != NodeKind::QualifiedName)
            folded = fold_floating_constant(arg, ti);
        if (!folded) folded = enum_variable_enumerator(*bare, ctx);
    }
    // #2266: folding a short/character cast must preserve its actual
    // type, not the promoted evaluation type. Placeholder NTTPs keep
    // this type in both their key and their substituted expression.
    if (folded && folded->kind == NodeKind::IntegerLit) {
        if (const auto type = nttp_literal_type(arg, ti);
            type && type->category == 3) {
            stamp_int_literal_kind(*folded, static_cast<IntKind>(type->detail));
        } else if (const auto kind = type ? std::nullopt : call_result_kind(arg, ctx)) {
            stamp_int_literal_kind(*folded, *kind);
        } else if (!type && calls_a_named_closure(arg)) {
            return nullptr;   // of which type? The evaluator knows.
        }
    }
    return folded;
}
}  // namespace

NodePtr fold_template_arg(const Node& arg, const target::TargetInfo& ti) {
    return fold_template_arg_q(arg, ti, nullptr);
}

NodePtr fold_template_arg(const Node& arg, SymbolTable& st) {
    if (is_template_arg_literal(arg) || tree_has_dependent_name_ref(arg)) return nullptr;
    const SizeofQuery sizes = [&st](const Node& query) {
        return ast_sizeof_query(query, st, nullptr);
    };
    const SelectedDefinitionQuery calls = [&st](const Node& call, Scope* from) {
        return constexpr_definition_of_call(st, call, from);
    };
    return fold_template_arg_q(arg, st.target_info(), &sizes, &calls);
}

long constant_evaluations_cut() { return g_constant_evaluations_cut; }

AsksTheBackend::AsksTheBackend() { ++g_asks_the_backend; }
AsksTheBackend::~AsksTheBackend() { --g_asks_the_backend; }
bool asks_the_backend() { return g_asks_the_backend > 0; }
long calls_left_to_the_backend() { return g_calls_left_to_the_backend; }

bool is_enumeration_value(const Node& arg, const target::TargetInfo& ti) {
    const auto type = nttp_literal_type(arg, ti);
    return type && type->category == 4 && nttp_value(arg, ti);
}

// #2698 — see fold_constants.h.
bool nttp_param_binds_object(const Node& params, std::size_t index) {
    if (params.kind != NodeKind::TemplateParamList
        || params.children.empty()) {
        return false;
    }
    const std::size_t pi = std::min(index, params.children.size() - 1);
    const Node* p = params.children[pi].get();
    if (!p || p->kind != NodeKind::TemplateNonTypeParam) return false;
    // Past the last parameter only a trailing PACK absorbs it.
    if (index >= params.children.size() && !p->is_pack) return false;
    return nttp_param_is_reference(*p);
}

bool nttp_param_is_reference(const Node& param) {
    const Node* p = &param;
    if (p->kind != NodeKind::TemplateNonTypeParam || p->children.empty()
        || !p->children[0])
        return false;
    // The declared type, cv and pinned aliases peeled (`using CR =
    // const int&; template<CR R>`).
    const Node* t = p->children[0].get();
    for (int hop = 0; t && hop < kArgReductionBackstop; ++hop) {
        t = ast_helpers::peel_cv(t);
        if (!t || t->kind == NodeKind::ReferenceType) break;
        const Declaration* d = t->resolved_decl;
        if (!d && t->kind == NodeKind::QualifiedName
            && !t->children.empty() && t->children.back()) {
            d = t->children.back()->resolved_decl;
        }
        t = (d && d->ast_node) ? ast_helpers::alias_target_of(*d->ast_node)
                               : nullptr;
    }
    return t && t->kind == NodeKind::ReferenceType;
}

namespace {
const Declaration* variable_named_by(const Node& arg) {
    const Node* a = &arg;
    while (a->kind == NodeKind::ParenExpr && a->children.size() == 1 && a->children[0]) a = a->children[0].get();
    if (a->kind == NodeKind::QualifiedName && !a->children.empty() && a->children.back()
        && !a->resolved_decl)
        a = a->children.back().get();
    if (a->kind != NodeKind::NameRef && a->kind != NodeKind::QualifiedName) return nullptr;
    const Declaration* d = a->resolved_decl;
    return d && d->kind == DeclKind::Variable && !d->is_template ? d : nullptr;
}
}  // namespace

bool names_a_variable(const Node& arg) { return variable_named_by(arg) != nullptr; }

bool names_an_automatic_variable(const Node& arg) {
    const Declaration* d = variable_named_by(arg);
    return d && !d->is_static_local && d->owning_scope
        && (d->owning_scope->kind == ScopeKind::Block
            || d->owning_scope->kind == ScopeKind::Function);
}

bool template_arg_binds_object(const Node& tid, std::size_t index) {
    if (tid.kind != NodeKind::TemplateId || tid.children.empty()
        || !tid.children[0]) {
        return false;
    }
    const Node* h = tid.children[0].get();
    const Declaration* d = h->resolved_decl;
    if (!d && h->kind == NodeKind::QualifiedName && !h->children.empty()
        && h->children.back()) {
        d = h->children.back()->resolved_decl;
    }
    // A member template named through an object or a dependent qualifier
    // (`o.f<c1>()`, `T::template g<c1>()`) before the call is resolved:
    // folding the name of a variable to its value would lose the object, so
    // it waits until the parameter it goes to is known. Not for a constant of
    // a class-template instance: its name says no value to a key, and nothing
    // folds it after the call is resolved.
    if (!d) {
        const Declaration* v = tid.children.size() >= 2 && tid.children[1]
                && index < tid.children[1]->children.size()
                && tid.children[1]->children[index]
            ? variable_named_by(*tid.children[1]->children[index]) : nullptr;
        const Scope* home = v ? v->owning_scope : nullptr;
        if (home && scope_pred::is_class(home)
            && (scope_inside_template(home)
                || (home->owning_decl && home->owning_decl->is_specialization))) {
            return false;
        }
        return tid.children.size() >= 2 && tid.children[1]
            && index < tid.children[1]->children.size()
            && tid.children[1]->children[index]
            && names_a_variable(*tid.children[1]->children[index])
            && !names_an_automatic_variable(*tid.children[1]->children[index]);
    }
    const auto params_of = [](const Declaration& t) -> const Node* {
        const Node* td = t.template_decl_node;
        if (!td && t.ast_node && t.ast_node->kind == NodeKind::TemplateDecl) {
            td = t.ast_node;
        }
        if (!td || td->kind != NodeKind::TemplateDecl || td->children.empty()
            || !td->children[0]) {
            return nullptr;
        }
        return td->children[0].get();
    };
    // `template<decltype(auto) V>` with `(x)`: a reference as well.
    const auto deduces_reference = [&](const Node& params) {
        if (index >= params.children.size() || tid.children.size() < 2 || !tid.children[1]
            || index >= tid.children[1]->children.size() || !params.children[index]
            || !tid.children[1]->children[index]) return false;
        const Node& p = *params.children[index];
        return nttp_identity_of_param(p) == NttpIdentity::TypedValue
            && nttp_identity_of_argument(p, *tid.children[1]->children[index]) == NttpIdentity::Structural;
    };
    if (const Node* params = params_of(*d)) {
        return nttp_param_binds_object(*params, index) || deduces_reference(*params);
    }
    if (d->specialization_of) {
        const Node* params = params_of(*d->specialization_of);
        return params && (nttp_param_binds_object(*params, index) || deduces_reference(*params));
    }
    // A call already resolved re-pins its head to the INSTANCE's
    // declaration (no parameter list of its own) before the
    // backend-aware wave walks it again. Read the primaries the
    // instance shares its scope and name with; every one of them must
    // agree, so an overload set that mixes a reference and a value
    // parameter at this position keeps the value fold.
    if (!d->is_specialization || !d->owning_scope) return false;
    const std::vector<Declaration*>* same =
        d->owning_scope->find_direct(d->name);
    if (!same) return false;
    bool any = false;
    for (const Declaration* p : *same) {
        if (!p || p == d || !p->is_template) continue;
        const Node* params = params_of(*p);
        if (!params) continue;
        if (!nttp_param_binds_object(*params, index)) return false;
        any = true;
    }
    return any;
}

// w11-r2 — [temp.arg.nontype]/2: a non-type template argument is a
// converted constant expression OF THE PARAMETER'S TYPE. Substitution
// copies the argument node as written (`S<2147483647>` for
// `template<long N>`), and a literal is typed by its suffix and value
// (`integer_literal_kind_of`), so without this stamp the substituted `N` read as an
// `int` and `N + 1` wrapped. The parameter type is peeled through cv
// and pinned aliases (`std::size_t`, `intmax_t`); a non-integral or
// unresolvable type leaves the literal as it is. The key speller reads
// only `int_value`, so the stamp never moves an instance key.
namespace {
// The integral BUILTIN a non-type parameter's declared type names: cv
// peeled, pinned aliases chased; null for anything else.
const Node* nttp_param_builtin(const Node& type) {
    const Node* t = &type;
    for (int hop = 0; t && hop < kArgReductionBackstop; ++hop) {
        t = ast_helpers::peel_cv(t);
        if (!t || t->kind == NodeKind::BuiltinType) break;
        const Declaration* d = t->resolved_decl;
        if (!d && t->kind == NodeKind::QualifiedName
            && !t->children.empty() && t->children.back()) {
            d = t->children.back()->resolved_decl;
        }
        t = (d && d->ast_node) ? ast_helpers::alias_target_of(*d->ast_node)
                               : nullptr;
    }
    return (t && t->kind == NodeKind::BuiltinType) ? t : nullptr;
}
}  // namespace

bool stamp_literal_as_type(Node& lit, const Node& type, const target::TargetInfo& ti) {
    if (lit.kind != NodeKind::IntegerLit) return false;
    const Node* t = nttp_param_builtin(type);
    if (!t) return false;
    // An integer kind other than bool (bool / floating / auto: not
    // stamped).
    const std::optional<IntKind> k = int_kind_of(*t);
    if (!k || *k == IntKind::Bool) return false;
    // [temp.arg.nontype]/2: the argument has the PARAMETER's type — its
    // own, not the promoted one (T2 review N2: `template <short N>` makes
    // `auto x = N;` a `short`).
    if (*k == IntKind::Int128 || *k == IntKind::UInt128) {
        // The literal carries 64 bits, and the signed ones are extended.
        const std::optional<IntKind> own = integer_literal_kind_of(lit, ti);
        if (!own || (lit.int_value < 0 && (*k == IntKind::UInt128 || !ti.is_signed(*own)))) return false;
        return stamp_int_literal_kind(lit, *k);
    }
    if (!int_kind_fits_folder(*k, ti)) return false;
    lit.int_value = narrow_to_builtin(ti, lit.int_value, *t);
    return stamp_int_literal_kind(lit, *k);
}

// w11-r3 — the same rule for an argument that is NOT an integer
// literal: a CharLit / BoolLit, an enumerator (any enumerator — this is
// a VALUE question, `EnumLeg::Any`), a constexpr name, `-1`, `'a' + 1`.
// Only for a parameter of type int / long / long long (signed or
// unsigned): the one family an IntegerLit carries EXACTLY, and for
// `bool`, which a BoolLit carries. A narrower
// parameter (char / wchar_t / charN_t / short) keeps the
// argument as written — an IntegerLit would re-type `C` as `int` and
// `pick(C)` would pick `pick(int)` (see `is_template_arg_literal`). An
// argument the folder cannot fold is left as it is (null).
NodePtr fold_nttp_argument_as_type(const Node& arg, const Node& type,
                                   const target::TargetInfo& ti) {
    if (arg.kind == NodeKind::IntegerLit) return nullptr;
    const Node* t = nttp_param_builtin(type);
    if (!t) return nullptr;
    // The kinds an IntegerLit carries exactly (`stamp_int_literal_kind`):
    // int, long, long long and their unsigned forms.
    const std::optional<IntKind> k = int_kind_of(*t);
    if (!k) return nullptr;
    switch (*k) {
        case IntKind::Int: case IntKind::UInt:
        case IntKind::Long: case IntKind::ULong:
        case IntKind::LongLong: case IntKind::ULongLong:
        case IntKind::Int128: case IntKind::UInt128:
        case IntKind::Bool:
            break;
        default:
            return nullptr;
    }
    if (*k == IntKind::Bool && arg.kind == NodeKind::BoolLit) return nullptr;
    EvalCtx ctx(ti);
    ctx.leg = EnumLeg::Any;
    const FoldedValue v = eval(arg, 0, ctx);
    if (*k == IntKind::Bool) {
        // 0 and 1 convert, any other integer narrows ([dcl.init.list]/7).
        if (v.kind == FoldedValue::Bool) return make_bool_lit(v.bool_val, arg);
        if (v.kind == FoldedValue::Int && (v.int_val == 0 || v.int_val == 1))
            return make_bool_lit(v.int_val == 1, arg);
        return nullptr;
    }
    NodePtr lit;
    if (v.kind == FoldedValue::Int) {
        lit = make_int_lit(ti, v.int_val, arg, v.ity);
    } else if (v.kind == FoldedValue::Bool) {
        lit = make_int_lit(ti, v.bool_val ? 1 : 0, arg);
    } else {
        return nullptr;
    }
    if (!stamp_literal_as_type(*lit, *t, ti)) return nullptr;
    return lit;
}

void reset_fold_constants_process_state() {
    g_enum_list_memo[0].clear();
    g_enum_list_memo[1].clear();
    g_enum_list_memo_target = nullptr;
    calls_of_the_backend().clear();
}

EnumeratorInitializerScope::EnumeratorInitializerScope(SymbolTable& table)
    : st(table), sizes([&table](const Node& query) { return ast_sizeof_query(query, table, nullptr); }),
      calls([&table](const Node& call, Scope* from) { return constexpr_definition_of_call(table, call, from); }),
      outer_(std::exchange(g_enumerator_initializers, this)) {}

EnumeratorInitializerScope::~EnumeratorInitializerScope() { g_enumerator_initializers = outer_; }

std::optional<std::int64_t> enumerator_value(const Declaration& d, const target::TargetInfo& ti) {
    if (d.kind != DeclKind::Enumerator) return std::nullopt;
    const FoldedValue v = fold_enumerator(ti, d, 0, EnumLeg::Any);
    if (v.kind != FoldedValue::Int) return std::nullopt;
    return v.int_val;
}

namespace {

// The least and greatest enumerator values of an enumeration with no
// fixed type, folded by the ONE enumerator fold (`enumerator_value`
// reads the same list), so an initialiser naming a sibling (`B = A | 1`)
// or a constant (`C = kBase + 1`) counts here too. A value that does not
// fold is NOT guessed (false). An empty list: [dcl.enum]/8 — values as
// if a single enumerator 0 (lo = hi = 0). #1842 — a value is read in ITS
// type: an `unsigned long long` value above INT64_MAX (`~0ull`) is its
// bit pattern (`hi_is_u64`), not a negative number.
bool unfixed_enum_bounds(const Node& ed, const target::TargetInfo& ti,
                         std::int64_t& lo, std::int64_t& hi,
                         bool& hi_is_u64) {
    const std::vector<const Node*> es = enumerators_of(ed);
    const std::vector<FoldedValue> vals =
        folded_enumerator_list(ti, ed, es, EnumLeg::Any);
    if (vals.size() != es.size()) return false;   // a re-entry
    lo = 0;
    hi = 0;
    bool any = false;
    bool above_i64 = false;
    std::uint64_t hi_u64 = 0;
    for (std::size_t k = 0; k < es.size(); ++k) {
        if (vals[k].kind != FoldedValue::Int) return false;
        if (is_u64_pattern(ti, vals[k])) {
            const std::uint64_t u = static_cast<std::uint64_t>(vals[k].int_val);
            if (!above_i64 || u > hi_u64) hi_u64 = u;
            above_i64 = true;
            continue;
        }
        const std::int64_t v = vals[k].int_val;
        if (!any || v < lo) lo = v;
        if (!any || v > hi) hi = v;
        any = true;
    }
    if (above_i64) hi = static_cast<std::int64_t>(hi_u64);
    hi_is_u64 = above_i64;
    return true;
}

// [dcl.enum]/5: a SCOPED enum with no enum-base has the fixed
// underlying type `int`.
bool is_scoped_enum(const Node& ed) {
    return ed.keyword_id == KeywordId::Class
           || ed.keyword_id == KeywordId::Struct;
}

}  // namespace

namespace {

// [dcl.enum]/5: with a fixed type the initializer converts to it without narrowing, and the
// value behind the last one has to have a place in it as well.
void enumerators_fit(const Node& decl, const target::TargetInfo& ti, Diagnostics& diag) {
    const std::vector<const Node*> es = enumerators_of(decl);
    const std::vector<FoldedValue> vals = folded_enumerator_list(ti, decl, es, EnumLeg::Any);
    const std::optional<IntKind> fixed = fixed_enum_kind(decl, ti);
    if (!fixed || vals.size() != es.size()) return;
    std::string type;
    NodePtr storage;
    const Node* const written = enum_underlying_type(decl, storage, ti);
    if (written && canonical::spell(*written, type, ti)) type = "'" + type + "'";
    else type = "the underlying type";
    const auto text = [&](const FoldedValue& v) {
        return is_u64_pattern(ti, v) ? std::to_string(static_cast<std::uint64_t>(v.int_val)) : std::to_string(v.int_val);
    };
    const auto refuse = [&](const Node& at, const std::string& value) {
        DiagnosticLocation loc;
        loc.line = static_cast<std::uint32_t>(at.start_loc.line);
        loc.column = static_cast<std::uint32_t>(at.start_loc.column);
        loc.tu_index = at.tu_index;
        if (!diag.has_error_at(loc)) diag.error(loc, "the enumerator value " + value + " has no place in " + type);
    };
    const auto fits = [&](const FoldedValue& v) {
        if (*fixed == IntKind::Bool) return v.int_val == 0 || v.int_val == 1;
        return int_kind_holds_value(*fixed, v.int_val, is_u64_pattern(ti, v), ti);
    };
    for (std::size_t k = 0; k < es.size(); ++k) {
        if (const Node* const init = enumerator_init(*es[k])) {
            EvalCtx ctx(ti);
            ctx.leg = EnumLeg::Any;
            ask_the_compilation(ctx);
            ctx.siblings = &es;
            ctx.sibling_vals = &vals;
            ctx.declared = k;
            ctx.enum_decl = &decl;
            const FoldedValue v = eval(*init, 1, ctx);
            if (v.kind == FoldedValue::Int && !fits(v)) refuse(*init, text(v));
        } else if (k > 0 && vals[k - 1].kind == FoldedValue::Int) {
            FoldedValue v = vals[k - 1];
            const std::string value = text(v) + " + 1";
            const bool last = v.int_val == (ity_unsigned(ti, v.ity) ? -1 : std::numeric_limits<std::int64_t>::max());
            if (!last) v.int_val = static_cast<std::int64_t>(static_cast<std::uint64_t>(v.int_val) + 1);
            if (last || !fits(v)) refuse(*es[k], value);
        }
    }
}

void enumerations(const Node& n, const target::TargetInfo& ti, Diagnostics& diag) {
    if (n.kind == NodeKind::TemplateDecl && !n.children.empty() && n.children[0] && !n.children[0]->children.empty())
        return;   // the instances are asked
    if (n.kind == NodeKind::EnumDecl) return enumerators_fit(n, ti, diag);
    for (const auto& c : n.children)
        if (c) enumerations(*c, ti, diag);
}

}  // namespace

void validate_enumerators(const Node& root, const InstanceRegistry& registry, const target::TargetInfo& ti,
                          Diagnostics& diag) {
    enumerations(root, ti, diag);
    for (const auto& instance : registry.entries())
        if (instance && instance->tree && !instance->pruned) enumerations(*instance->tree, ti, diag);
}

const Node* enum_underlying_type(const Node& ed, NodePtr& storage,
                                 const target::TargetInfo& ti) {
    if (ed.kind != NodeKind::EnumDecl) return nullptr;
    const ast_helpers::EnumDeclParts parts = ast_helpers::enum_decl_parts(ed);
    if (parts.base) return parts.base;   // [dcl.enum]/5: the fixed type
    if (is_scoped_enum(ed)) {
        storage = int_kind_type_node(IntKind::Int, ed);
        return storage.get();
    }
    // No fixed type: [dcl.enum]/7 leaves the type implementation-
    // defined but it must represent every enumerator value — the target
    // ABI's choice (`unfixed_enum_underlying_kind`, #2314).
    std::int64_t lo = 0, hi = 0;
    bool hi_is_u64 = false;
    if (!unfixed_enum_bounds(ed, ti, lo, hi, hi_is_u64)) return nullptr;
    // A GNU `packed` enumeration: the smallest type instead (ast.h
    // `gnu_packed`).
    const std::optional<IntKind> k = ed.gnu_packed
        ? packed_enum_underlying_kind(lo, hi, hi_is_u64, ti)
        : unfixed_enum_underlying_kind(lo, hi, hi_is_u64, ti);
    if (!k) return nullptr;   // no type holds them all: refuse, never guess
    storage = int_kind_type_node(*k, ed);
    return storage.get();
}

const Node* enum_promotion_type(const Node& ed, NodePtr& storage,
                                const target::TargetInfo& ti) {
    if (ed.kind != NodeKind::EnumDecl || is_scoped_enum(ed)) return nullptr;
    const ast_helpers::EnumDeclParts parts = ast_helpers::enum_decl_parts(ed);
    if (parts.base) return parts.base;   // [conv.prom]/4
    std::int64_t lo = 0, hi = 0;
    bool hi_is_u64 = false;
    if (!unfixed_enum_bounds(ed, ti, lo, hi, hi_is_u64)) return nullptr;
    const std::optional<IntKind> k =
        unfixed_enum_promoted_kind(lo, hi, hi_is_u64, ti);
    if (!k) return nullptr;
    storage = int_kind_type_node(*k, ed);
    return storage.get();
}

std::optional<bool> enum_values_fit(const Node& ed, target::IntKind to,
                                    const target::TargetInfo& ti,
                                    std::optional<target::IntKind> fixed_base,
                                    EnumValuesRefusal* why) {
    const auto refuse = [why](EnumValuesRefusal r) -> std::optional<bool> {
        if (why) *why = r;
        return std::nullopt;
    };
    if (ed.kind != NodeKind::EnumDecl) return refuse(EnumValuesRefusal::NotAnEnum);
    const unsigned to_width = int_width(to, ti);
    if (to_width == 0) return false;   // a kind the target lacks holds nothing
    const bool to_signed = int_is_signed(to, ti);
    const ast_helpers::EnumDeclParts parts = ast_helpers::enum_decl_parts(ed);
    if (parts.base || is_scoped_enum(ed)) {
        // A fixed underlying type ([dcl.enum]/5: `int` for a scoped enum
        // with no enum-base): the values are exactly that type's. A
        // written enum-base is the CALLER's to resolve (an alias, an
        // alias template, a `decltype`), since this folder has no scope.
        if (parts.base && !fixed_base) {
            return refuse(EnumValuesRefusal::BaseUnresolved);
        }
        return int_kind_holds_all_of(to, parts.base ? *fixed_base : IntKind::Int, ti);
    }
    std::int64_t lo = 0, hi = 0;
    bool hi_is_u64 = false;
    if (!unfixed_enum_bounds(ed, ti, lo, hi, hi_is_u64)) {
        return refuse(EnumValuesRefusal::ValuesUnknown);
    }
    // No fixed type: the hypothetical integer type of minimal width.
    // `mag` is the greatest magnitude its value bits must reach — e_max,
    // or -(e_min+1) when an enumerator is negative ([dcl.enum]/8's b_min
    // = -(b_max+1)); M = the bits of `mag`.
    const bool negative = lo < 0;
    // A negative enumerator next to one above INT64_MAX: no integral
    // type represents both, and the enumeration is ill-formed (/7).
    if (negative && hi_is_u64) return refuse(EnumValuesRefusal::NoIntegralType);
    std::uint64_t mag = static_cast<std::uint64_t>(hi);
    if (negative) {
        const std::uint64_t neg_mag = static_cast<std::uint64_t>(-(lo + 1));
        if (hi < 0) mag = 0;
        if (neg_mag > mag) mag = neg_mag;
    }
    unsigned m = 0;
    while (m < 64 && (mag >> m) != 0) ++m;
    // Value bits of `to` other than a sign bit.
    const unsigned to_value_bits = to_signed ? to_width - 1 : to_width;
    if (negative) return to_signed && to_value_bits >= m;   // -2^M .. 2^M-1
    return to_value_bits >= m;                               // 0 .. 2^M-1
}

const Node* underlying_type_intrinsic_arg(const Node& n) {
    if (n.kind != NodeKind::TemplateId || n.children.size() < 2) return nullptr;
    const Node* head = n.children[0].get();
    const Node* args = n.children[1].get();
    if (!head || head->kind != NodeKind::NameRef
        || head->text != "__underlying_type") {
        return nullptr;
    }
    if (!args || args->kind != NodeKind::TemplateArgList
        || args->children.size() != 1 || !args->children[0]) {
        return nullptr;
    }
    return args->children[0].get();
}

const Node* enumeration_named(const Node& type) {
    const Declaration* d = enumeration_type_decl_named(type);
    return d ? d->ast_node.get() : nullptr;
}

bool enumeration_value_keyable(const Declaration& enumeration) {
    if (enumeration.kind != DeclKind::Type || !enumeration.ast_node
        || enumeration.ast_node->kind != NodeKind::EnumDecl
        || enumeration.name.empty()) {
        return false;
    }
    for (const Scope* s = enumeration.owning_scope; s; s = s->parent) {
        switch (s->kind) {
            // An inline or unnamed namespace is spelled too (#3169:
            // `v::v1::E`, `p::{anonymous}::E`), so `p::E` and the `E`
            // of an unnamed namespace in `p` key their values apart.
            case ScopeKind::Namespace:
            case ScopeKind::Global:
            case ScopeKind::ModulePurview:
                break;
            case ScopeKind::Class: {
                const Declaration* oc = s->owning_decl;
                if (!oc || oc->name.empty() || oc->template_decl_node
                    || oc->is_template || oc->is_specialization
                    || oc->is_dependent
                    || oc->name.find('<') != std::string_view::npos) {
                    return false;
                }
                break;
            }
            default:   // a function / block / template-parameter scope
                return false;
        }
    }
    return true;
}

const Declaration* enumerator_named_in(const Declaration& enumeration,
                                       std::string_view name) {
    return plain_enumerator_member(&enumeration, name);
}

const Declaration* enumeration_type_decl_named(const Node& type) {
    // The enumeration the node names: `const E` / `volatile E` peel to
    // E (cv is not part of the underlying type), and a pinned alias of
    // an enum (`using XA = XE;`, `typedef BigE BA;`) to its target —
    // bounded, because an alias chain is data (the one backstop).
    const Node* t = &type;
    const Declaration* d = nullptr;
    for (int hop = 0; t && hop < kArgReductionBackstop; ++hop) {
        t = ast_helpers::peel_cv(t);
        if (!t) return nullptr;
        d = t->resolved_decl;
        if (!d && t->kind == NodeKind::QualifiedName
            && !t->children.empty() && t->children.back()) {
            d = t->children.back()->resolved_decl;
        }
        // An alias is filed as a Type (or TypeAlias) Declaration over
        // its UsingAliasDecl / TypedefDecl (scope_builder).
        const Node* tgt = (d && d->ast_node)
            ? ast_helpers::alias_target_of(*d->ast_node) : nullptr;
        if (!tgt) break;
        t = tgt;
        d = nullptr;
    }
    if (!d || d->kind != DeclKind::Type || !d->ast_node
        || d->ast_node->kind != NodeKind::EnumDecl) {
        return nullptr;
    }
    return d;
}

NodePtr underlying_type_for(const Node& type, const target::TargetInfo& ti,
                            SymbolTable* st) {
    NodePtr denoted;
    if (const Node* t = ast_helpers::peel_cv(&type); st && t && t->kind == NodeKind::DecltypeExpr)
        denoted = reduce_decltype_template_arg(*t, *st);
    const Node* ed = enumeration_named(denoted ? *denoted : type);
    if (!ed) return nullptr;
    NodePtr storage;
    const Node* u = enum_underlying_type(*ed, storage, ti);
    if (!u) return nullptr;
    NodePtr out = storage ? std::move(storage) : deep_copy(*u);
    out->start_loc = type.start_loc;
    out->end_loc = type.end_loc;
    return out;
}

const Node* enumeration_of_sizeof_operand(const Node& operand) {
    const Node* o = peel_sizeof_parens(&operand);
    if (!o) return nullptr;
    // An enumerator read after its enumeration's closing brace has the
    // enumeration's type ([dcl.enum]/5).
    const Declaration* d = o->resolved_decl;
    if (!d && o->kind == NodeKind::QualifiedName && !o->children.empty()
        && o->children.back()) {
        d = o->children.back()->resolved_decl;
    }
    if (d && d->kind == DeclKind::Enumerator) return d->enum_decl_node;
    // `E{}`, `E()`, `E(x)` and a cast to E are prvalues of type E.
    if ((o->kind == NodeKind::CallExpr || o->kind == NodeKind::CastExpr
         || (o->kind == NodeKind::NamedCast
             && o->keyword_id == KeywordId::StaticCast))
        && o->children.size() == 2 && o->children[0]) {
        return enumeration_named(*o->children[0]);
    }
    return enumeration_named(*o);
}

std::int64_t enum_sizeof_or_alignof(const Node& n, const target::TargetInfo& ti) {
    if ((n.kind != NodeKind::SizeofExpr && n.kind != NodeKind::SizeofType)
        || n.children.size() != 1 || !n.children[0]) {
        return -1;
    }
    const Node* op = peel_sizeof_parens(n.children[0].get());
    if (!op) return -1;
    NodePtr storage;
    if (const Node* from = promoting_unary_operand(*op)) {
        // [conv.prom]/3-4: an unscoped enumeration promotes (a scoped one
        // does not, and `+e` of it is ill-formed: no answer).
        const Node* ed = enumeration_of_sizeof_operand(*from);
        // A function that takes the enumeration returns what it says.
        if (op->resolved_decl) return -1;
        if (ed && g_enumerator_initializers) {
            OperandShape operand;
            operand.kind = OperandShape::Enum;
            operand.enum_decl = ed;
            const auto& named = g_enumerator_initializers->st.operators_named("operator" + std::string(punct_spelling(op->punct_id)));
            if (std::any_of(named.begin(), named.end(), [&](const Declaration* f) {
                    return provably_viable(*f, *op, {operand}, /*later_too=*/true) || takes_operands(*f, {operand}); })) return -1;
        }
        const Node* type = ed ? through_pinned_aliases(
                                    enum_promotion_type(*ed, storage, ti))
                              : nullptr;
        const std::optional<IntKind> k =
            type ? int_kind_of(*type) : std::nullopt;
        if (!k) return -1;
        const target::ScalarRep r = ti.int_rep(promoted_int_kind(*k, ti));
        if (!r.size) return -1;
        return n.keyword_id == KeywordId::Alignof ? asked_alignment(n, r.size, r.align) : r.size;
    }
    const Node* ed = enumeration_of_sizeof_operand(*op);
    const Node* type = ed ? through_pinned_aliases(
                                enum_underlying_type(*ed, storage, ti))
                          : nullptr;
    if (!type) return -1;
    return n.keyword_id == KeywordId::Alignof ? asked_alignment(n, builtin_sizeof(*type, ti), builtin_alignof(*type, ti))
                                              : builtin_sizeof(*type, ti);
}

bool explicit_condition_is_false(const Node& arg, const target::TargetInfo& ti) {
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
    if (auto folded = try_fold_constant(*inner, ti)) {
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
// The operator is folded by NAME: we index every function-ish
// declaration by its unqualified name and remember whether EVERY
// declaration spelled that way carries a non-throwing exception
// specification. A name we never saw at all (builtins, `std::` entities
// behind stubs, callees through pointers) stays "unknown", and unknown
// keeps the historical answer `true`: only a declaration in hand that
// says "this can throw" moves an answer to `false`. A declaration whose
// `noexcept(condition)` is not decided yet makes the answer wait for
// `stamp_exception_specs`.

// What one declaration's exception specification says.
enum class SpecState { Nothrow, Throwing, Undecided };

bool is_function_like(NodeKind k) {
    switch (k) {
        case NodeKind::FuncDecl:
        case NodeKind::FuncDef:
        case NodeKind::CtorDecl:
        case NodeKind::CtorDef:
        case NodeKind::DtorDecl:
        case NodeKind::DtorDef:
        case NodeKind::OutOfLineDtorDef:
        case NodeKind::LambdaExpr:
        case NodeKind::FunctionType:
            return true;
        default:
            return false;
    }
}

Node* exception_spec_child(Node& fn) {
    if (!is_function_like(fn.kind)) return nullptr;
    for (auto& c : fn.children) {
        if (c && c->kind == NodeKind::NoexceptSpec) return c.get();
    }
    return nullptr;
}

SpecState spec_state(const Node& fn) {
    const Node* spec = exception_spec_of(fn);
    if (!spec) return fn.is_noexcept ? SpecState::Nothrow : SpecState::Throwing;
    if (spec->keyword_id == KeywordId::True) return SpecState::Nothrow;
    if (spec->keyword_id == KeywordId::False) return SpecState::Throwing;
    return SpecState::Undecided;
}

// Record a decided condition: on the NoexceptSpec, and in the flag every
// other reader consults. A FunctionType keeps only the flag — its
// identity ([dcl.fct]/13) is "noexcept or not", and the structural type
// comparisons read its children.
void stamp_spec(Node& fn, bool value) {
    fn.is_noexcept = value;
    if (fn.kind == NodeKind::FunctionType) {
        auto& kids = fn.children;
        for (std::size_t i = 0; i < kids.size(); ++i) {
            if (kids[i] && kids[i]->kind == NodeKind::NoexceptSpec) {
                kids.erase(kids.begin() + static_cast<std::ptrdiff_t>(i));
                break;
            }
        }
        return;
    }
    if (Node* spec = exception_spec_child(fn)) {
        spec->keyword_id = value ? KeywordId::True : KeywordId::False;
    }
}

// One indexed declaration: its node, and (post-scope) the scope its
// condition is looked up from and the template parameter list of an
// enclosing template head.
struct IndexedDecl {
    const Node* fn = nullptr;
    const Scope* scope = nullptr;
    const Node* template_params = nullptr;
    // The TemplateDecl whose parameter list `template_params` is: what
    // deduction from a call's arguments reads (#2943).
    const Node* template_decl = nullptr;
    // A member of a class template: the class's parameter list and name.
    const Node* class_params = nullptr;
    std::string_view class_name;
    // Declared in a class body: never what `N::f(…)` calls for a
    // namespace `N`.
    bool in_class = false;
    // That class.
    const Node* owner = nullptr;

    bool operator==(const IndexedDecl& o) const {
        return fn == o.fn && scope == o.scope && template_params == o.template_params
            && template_decl == o.template_decl && class_params == o.class_params
            && class_name == o.class_name && in_class == o.in_class && owner == o.owner;
    }
};

bool arity_admits(const Node& fn, std::size_t nargs);

// The scope a class is declared in; its own template head is none.
const Scope* home_scope(const Scope* s) {
    while (s && s->kind == ScopeKind::TemplateParams) s = s->parent;
    return s;
}

class NoexceptIndex {
public:
    // `kept`: the index outlives the question it is built for, so the nodes
    // it names are marked (`NodeLiveTicket`).
    NoexceptIndex(const Node& root, SymbolTable* st, bool kept = false) : st_(st), kept_(kept) {
        scan(root, st ? &st->root() : nullptr, nullptr, nullptr, {}, nullptr);
    }

    bool same_as(const NoexceptIndex& o) const {
        return by_name_ == o.by_name_ && by_destructor_ == o.by_destructor_ && classes_ == o.classes_
            && homes_ == o.homes_ && by_variable_ == o.by_variable_ && variable_names_ == o.variable_names_
            && implicit_default_ == o.implicit_default_ && subobjects_ == o.subobjects_
            && function_alias_names_ == o.function_alias_names_;
    }

    // Every class defined under `name`, with the scope it is declared in
    // (null before scopes exist); a specialisation is not among them.
    const std::vector<std::pair<const Node*, const Scope*>>* classes(std::string_view name) const {
        auto it = classes_.find(std::string(name));
        return it == classes_.end() ? nullptr : &it->second;
    }

    // Can `d`, a constructor or a destructor found by the class's name alone,
    // be one of `cls`? `struct D { D(int); };` is not what `D(1)` constructs in
    // a namespace with a `D` of its own.
    bool may_belong_to(const IndexedDecl& d, const Declaration& cls, std::string_view name) const {
        const Scope* const home = home_scope(cls.owning_scope);
        const auto* defined = classes(name);
        if (!home || !defined) return true;
        const auto in = [&](const Scope* s) { return s == home; };
        // Only a class the index holds can be told from another one.
        if (std::none_of(defined->begin(), defined->end(), [&](const auto& c) { return in(c.second); }))
            return true;
        if (!d.owner) return defined->size() == 1;
        const auto it = homes_.find(d.owner);
        return it == homes_.end() || in(it->second);
    }

    // Every declaration indexed under `name`, or null when unknown.
    const std::vector<IndexedDecl>* lookup(std::string_view name) const {
        auto it = by_name_.find(std::string(name));
        return it == by_name_.end() ? nullptr : &it->second;
    }

    // The lambda / function-pointer variable `var` (a VarDecl), or null.
    const IndexedDecl* variable(const Node* var) const {
        auto it = by_variable_.find(var);
        return it == by_variable_.end() ? nullptr : &it->second;
    }

    // Does some indexed variable carry this name?
    bool names_variable(std::string_view name) const {
        return variable_names_.count(std::string(name)) != 0;
    }

    // Does some variable or parameter that is not called through its own type carry this name?
    // Asked before scopes exist.
    bool names_object(std::string_view name) const { return objects_.count(std::string(name)) != 0; }

    // Is this the name of a class whose default constructor is implicit or defaulted?
    bool names_class_without_specification(std::string_view name) const {
        return implicit_default_.count(std::string(name)) != 0;
    }

    // Is this the name of a class whose bases and members say what its implicit destructor throws?
    bool names_class_with_subobjects(std::string_view name) const {
        return subobjects_.count(std::string(name)) != 0;
    }

    // Every destructor of a class spelled `class_name`, or null.
    const std::vector<IndexedDecl>* destructors(std::string_view class_name) const {
        auto it = by_destructor_.find(std::string(class_name));
        return it == by_destructor_.end() ? nullptr : &it->second;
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

private:
    static bool is_named_function_decl(NodeKind k) {
        switch (k) {
            case NodeKind::FuncDecl:
            case NodeKind::FuncDef:
            case NodeKind::CtorDecl:
            case NodeKind::CtorDef:
                // Dtor nodes are deliberately NOT indexed: a dtor is
                // implicitly non-throwing ([except.spec]/8) but its
                // AST node carries a specification only when spelled,
                // and it shares its NameRef with the class — indexing
                // it would poison the class-name key every ctor of
                // that class keys under.
                return true;
            default:
                return false;
        }
    }

    void scan(const Node& n, const Scope* scope, const Node* template_decl,
              const Node* class_params, std::string_view class_name, const Node* owner) {
        const Scope* const outer = scope;
        if (st_) {
            if (const Scope* s = st_->scope_for(&n)) scope = s;
        }
        const Node* template_params = template_decl ? template_decl->children[0].get() : nullptr;
        if (n.kind == NodeKind::ClassDecl && n.children.size() >= 2 && n.children[0]
            && n.children[0]->kind == NodeKind::NameRef) {
            for (const auto& body : n.children) {
                if (!body || body->kind != NodeKind::ClassBody) continue;
                const bool written = std::any_of(body->children.begin(), body->children.end(), [](const NodePtr& m) {
                    const Node* fn = m.get();
                    while (fn && (fn->kind == NodeKind::DeclModifierList || fn->kind == NodeKind::TemplateDecl))
                        fn = fn->children.empty() ? nullptr : fn->children.back().get();
                    return fn && (fn->kind == NodeKind::CtorDecl || fn->kind == NodeKind::CtorDef)
                        && !fn->is_defaulted && arity_admits(*fn, 0);
                });
                if (!written) implicit_default_.insert(std::string(n.children[0]->text));
                const auto member = [](const NodePtr& m) {
                    const Node* d = m.get();
                    while (d && d->kind == NodeKind::DeclModifierList)
                        d = d->children.empty() ? nullptr : d->children.back().get();
                    return d && d->kind == NodeKind::VarDecl && !d->children.empty() && d->children[0]
                        && d->children[0]->kind != NodeKind::BuiltinType && d->children[0]->kind != NodeKind::PointerType;
                };
                if (std::any_of(body->children.begin(), body->children.end(), member)
                    || std::any_of(n.children.begin(), n.children.end(), [](const NodePtr& c) {
                           return c && (c->kind == NodeKind::BaseSpec || c->kind == NodeKind::BaseSpecList); }))
                    subobjects_.insert(std::string(n.children[0]->text));
            }
        }
        if (is_named_function_decl(n.kind)) {
            std::string_view name = declared_name(n);
            if (!name.empty()) {
                mark(&n);
                mark(template_decl);
                by_name_[std::string(name)].push_back(
                    {&n, scope, template_params, template_decl, class_params, class_name,
                     owner != nullptr, owner});
            }
        }
        // A destructor, keyed apart by its CLASS's name (its first
        // NameRef — `OutOfLineDtorDef` spells the class first too): a
        // class temporary the operand creates is destroyed at the end of
        // the full-expression (#2890).
        if ((n.kind == NodeKind::DtorDecl || n.kind == NodeKind::DtorDef
             || n.kind == NodeKind::OutOfLineDtorDef)
            && !n.children.empty() && n.children[0]
            && n.children[0]->kind == NodeKind::NameRef) {
            mark(&n);
            by_destructor_[std::string(n.children[0]->text)].push_back(
                {&n, scope, template_params, template_decl, class_params, class_name,
                 owner != nullptr, owner});
        }
        // `auto l = [...](...) noexcept(c) {...};` — a call `l()` runs
        // the closure's call operator, whose exception specification is
        // the lambda's ([expr.prim.lambda.closure]/1).
        if (n.kind == NodeKind::VarDecl && n.children.size() >= 3
            && n.children[1] && n.children[1]->kind == NodeKind::NameRef
            && n.children[2] && n.children[2]->kind == NodeKind::LambdaExpr) {
            add_variable(n, n.children[2].get(), scope);
        }
        // `void (*fp)() noexcept(c);` — a call `fp()` goes through the
        // pointer's function type, whose specification is the type's
        // ([dcl.fct]/13). A parameter is such a variable too (#2891:
        // `bool h(void (*f)()) { return noexcept(f()); }`), and one of
        // function type is a pointer to it ([dcl.fct]/5).
        const bool var_like = n.kind == NodeKind::VarDecl || n.kind == NodeKind::ParamDecl;
        if (n.kind == NodeKind::ParamDecl && n.children.size() >= 2
            && n.children[0] && n.children[1]
            && n.children[1]->kind == NodeKind::NameRef
            && n.children[0]->kind == NodeKind::FunctionType) {
            add_variable(n, n.children[0].get(), scope);
        } else if (var_like && n.children.size() >= 2
            && n.children[0] && n.children[1]
            && n.children[1]->kind == NodeKind::NameRef
            && (n.children[0]->kind == NodeKind::PointerType
                || n.children[0]->kind == NodeKind::ReferenceType)
            && n.children[0]->children.size() == 1 && n.children[0]->children[0]
            && n.children[0]->children[0]->kind == NodeKind::FunctionType) {
            add_variable(n, n.children[0]->children[0].get(), scope);
        } else if (var_like && n.children.size() >= 2
                   && n.children[0] && n.children[1]
                   && n.children[1]->kind == NodeKind::NameRef) {
            // #3026 — the same call through a function type an ALIAS
            // names: `G* fp` with `using G = int(int);`, `GP fp` with
            // `using GP = int (*)(int);`, `G& r`. Read through the
            // alias pins once scopes exist; before that nothing is
            // pinned, so a call through a variable whose type names a
            // function-type alias waits (answered "cannot throw" here,
            // it was folded to `true` for good).
            if (const Node* fn = st_ ? pinned_callee_function_type(n.children[0].get())
                                     : nullptr) {
                add_variable(n, fn, scope);
            } else if (!st_) {
                (names_function_alias(n.children[0].get()) ? variable_names_ : objects_)
                    .insert(std::string(n.children[1]->text));
            }
        }
        // Aliases that name a function type or a pointer / reference to
        // one, by their declared name (pass 1 has no pins to read).
        if (n.kind == NodeKind::UsingAliasDecl || n.kind == NodeKind::TypedefDecl) {
            const Node* name = ast_helpers::alias_name_of(n);
            const Node* target = ast_helpers::alias_target_of(n);
            if (name && name->kind == NodeKind::NameRef && !name->text.empty()
                && target && names_function_alias(target, /*bare_function=*/true)) {
                function_alias_names_.insert(std::string(name->text));
            }
        }
        const Node* template_for_children = nullptr;
        if (n.kind == NodeKind::TemplateDecl && !n.children.empty() && n.children[0]
            && n.children[0]->kind == NodeKind::TemplateParamList) {
            template_for_children = &n;
        } else if (n.kind == NodeKind::DeclModifierList) {
            // `template<class A> constexpr int f(A&&) noexcept(c)`: the
            // specifiers sit between the template and its declaration.
            template_for_children = template_decl;
        }
        // `template<class T> struct C { … }`: its members' conditions
        // are decided per specialisation named at a call.
        if (n.kind == NodeKind::ClassDecl) {
            owner = &n;
            mark(&n);
            mark(template_decl);
            mark(template_params);
            homes_[&n] = home_scope(outer);
            if (n.children.size() >= 2 && n.children[0] && n.children[0]->kind == NodeKind::NameRef)
                classes_[std::string(n.children[0]->text)].push_back({&n, home_scope(outer)});
            class_params = template_params;
            class_name = {};
            if (class_params && !n.children.empty() && n.children[0]
                && n.children[0]->kind == NodeKind::NameRef) {
                class_name = n.children[0]->text;
            }
        }
        for (const auto& c : n.children) {
            if (c) scan(*c, scope, template_for_children, class_params, class_name, owner);
        }
    }

    // A variable is keyed by its declaration, never by its name: only a
    // call whose name lookup reached THAT variable runs its closure or
    // pointee, while `x.get()` or `N::get()` never does, whatever
    // variable named `get` sits elsewhere in the TU.
    void add_variable(const Node& var, const Node* fn, const Scope* scope) {
        mark(&var);
        mark(fn);
        by_variable_[&var] = {fn, scope, nullptr, nullptr, nullptr, {}};
        variable_names_.insert(std::string(var.children[1]->text));
    }

    // #3026 — the function type a variable of declared type `t` calls
    // through when `t` is a pointer or reference to one, every alias on
    // the way read through its pin (`G*`, `GP`, `const GP`, `G2*` over
    // `using G2 = G;`); null for anything else.
    static const Node* pinned_callee_function_type(const Node* t) {
        t = through_pinned_aliases(t);
        if (!t || (t->kind != NodeKind::PointerType && t->kind != NodeKind::ReferenceType)
            || t->children.size() != 1) {
            return nullptr;
        }
        t = through_pinned_aliases(t->children[0].get());
        return t && t->kind == NodeKind::FunctionType ? t : nullptr;
    }

    // Before pins: does the written type `t` name a function type, or a
    // pointer / reference to one, through an alias already recorded in
    // `function_alias_names_` (by leaf name, so it over-approximates —
    // it only ever makes a call wait)? With `bare_function` a written
    // function type counts too (an alias's own target).
    bool names_function_alias(const Node* t, bool bare_function = false) const {
        t = ast_helpers::peel_cv(t);
        if (t && (t->kind == NodeKind::PointerType || t->kind == NodeKind::ReferenceType)
            && t->children.size() == 1) {
            t = ast_helpers::peel_cv(t->children[0].get());
            bare_function = true;
        }
        if (!t) return false;
        if (bare_function && t->kind == NodeKind::FunctionType) return true;
        std::string_view leaf;
        if (t->kind == NodeKind::NameRef) {
            leaf = t->text;
        } else if (t->kind == NodeKind::QualifiedName && !t->children.empty()
                   && t->children.back() && t->children.back()->kind == NodeKind::NameRef) {
            leaf = t->children.back()->text;
        }
        return !leaf.empty() && function_alias_names_.count(std::string(leaf)) != 0;
    }

    void mark(const Node* n) const {
        if (kept_ && n) n->live_ticket_.name_in_cache();
    }

    SymbolTable* st_ = nullptr;
    bool kept_ = false;
    std::unordered_map<std::string, std::vector<IndexedDecl>> by_name_;
    std::unordered_map<std::string, std::vector<IndexedDecl>> by_destructor_;
    std::unordered_map<std::string, std::vector<std::pair<const Node*, const Scope*>>> classes_;
    std::unordered_map<const Node*, const Scope*> homes_;
    std::unordered_map<const Node*, IndexedDecl> by_variable_;
    std::unordered_set<std::string> variable_names_, objects_;
    std::unordered_set<std::string> implicit_default_, subobjects_;
    std::unordered_set<std::string> function_alias_names_;   // #3026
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
                if (part && part->kind == NodeKind::TemplateId) return callee_name(*part);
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

// The class a type name or the callee of `C(…)`, `N::C<int>{…}` is pinned to
// or finds from `scope`; null for anything else, an alias included.
const Declaration* class_named_by(const Node& name, SymbolTable& st, const Scope* scope) {
    const Node* n = &name;
    bool qualified = false;
    while (n && n->kind != NodeKind::NameRef) {
        if (n->children.empty()) return nullptr;
        if (n->kind == NodeKind::QualifiedName) {
            qualified = true;
            n = n->children.back().get();
        } else if (n->kind == NodeKind::TemplateId || n->kind == NodeKind::ParenExpr) {
            n = n->children[0].get();
        } else {
            return nullptr;
        }
    }
    if (!n) return nullptr;
    const Declaration* d = n->resolved_decl;
    if (!d && !qualified && scope) {
        LookupRequest req;
        req.path = {n->text};
        req.from_scope = const_cast<Scope*>(scope);
        req.kind = LookupKind::Ordinary;
        const LookupResult res = ::lookup(st, req);
        if (!res.is_ambiguous && res.candidates.size() == 1) d = res.candidates.front();
    }
    return d && d->kind == DeclKind::Type && d->ast_node && d->ast_node->kind == NodeKind::ClassDecl
        ? d : nullptr;
}

// Before scopes exist nothing says which of several classes called `name` is
// meant: does `throwing`, asked of the members of each, tell them apart?
template <class F>
bool classes_disagree(const NoexceptIndex& index, std::string_view name,
                      const std::vector<IndexedDecl>& members, const F& throwing) {
    const auto* defined = index.classes(name);
    if (!defined || defined->size() < 2) return false;
    std::size_t with = 0;
    for (const auto& c : *defined)
        with += std::any_of(members.begin(), members.end(), [&](const IndexedDecl& d) {
            return d.owner == c.first && throwing(d);
        });
    return with != 0 && with != defined->size();
}

// The explicit template-argument list of a call's callee, `f<A, B>(…)`, `x.f<A>(…)`.
const Node* callee_template_args(const Node& callee) {
    if ((callee.kind == NodeKind::MemberAccess || callee.kind == NodeKind::QualifiedName) && callee.children.size() >= 2
        && callee.children.back() && callee.children.back()->kind == NodeKind::TemplateId)
        return callee_template_args(*callee.children.back());
    if (callee.kind == NodeKind::ParenExpr && callee.children.size() == 1
        && callee.children[0]) {
        return callee_template_args(*callee.children[0]);
    }
    if (callee.kind == NodeKind::TemplateId && callee.children.size() >= 2
        && callee.children[1]
        && callee.children[1]->kind == NodeKind::TemplateArgList) {
        return callee.children[1].get();
    }
    return nullptr;
}

// Bind each parameter of `params` (a TemplateParamList) to the argument
// written in the same position of `args`. False for anything but one
// plain argument per parameter (packs, defaults).
bool bind_written_args(const Node& params, const Node& args, SubstitutionMap& mapping) {
    if (params.children.size() != args.children.size()) return false;
    for (std::size_t k = 0; k < params.children.size(); ++k) {
        const Node* p = params.children[k].get();
        const Node* a = args.children[k].get();
        if (!p || !a || p->is_pack || a->kind == NodeKind::PackExpansion) return false;
        const std::string_view nm = ast_helpers::template_param_name(*p);
        if (nm.empty()) return false;
        mapping[nm] = a;
    }
    return true;
}

// `obj.m(…)` where `obj` is a variable declared as the class template
// specialisation `C<A…>` (cv / reference peeled): the written argument
// list, so a member's condition can be decided for that specialisation.
const Node* object_template_args(const Node& callee, std::string_view class_name) {
    if (class_name.empty() || callee.kind != NodeKind::MemberAccess
        || callee.children.size() != 2 || !callee.children[0]) return nullptr;
    const Node& obj = *callee.children[0];
    if (obj.kind != NodeKind::NameRef || !obj.resolved_decl) return nullptr;
    const Declaration* v = obj.resolved_decl;
    if (v->kind != DeclKind::Variable || !v->ast_node
        || v->ast_node->kind != NodeKind::VarDecl || v->ast_node->children.empty()) {
        return nullptr;
    }
    const Node* type = v->ast_node->children[0].get();
    for (int hop = 0; type && hop < 4; ++hop) {
        if ((type->kind == NodeKind::QualifiedType || type->kind == NodeKind::ReferenceType)
            && !type->children.empty()) {
            type = type->children.back().get();
            continue;
        }
        break;
    }
    if (!type || type->kind != NodeKind::TemplateId || type->children.size() < 2
        || !type->children[0] || type->children[0]->kind != NodeKind::NameRef
        || type->children[0]->text != class_name || !type->children[1]
        || type->children[1]->kind != NodeKind::TemplateArgList) return nullptr;
    return type->children[1].get();
}

// The class whose member `callee` names: the type of the object `w().f`, `p->f`, or
// what `W<char>::f` is qualified with. Null when that is no written type.
NodePtr class_of_member_callee(const Node& callee, SymbolTable& st, const Scope* scope) {
    NodePtr type;
    if (callee.kind == NodeKind::MemberAccess && !callee.children.empty() && callee.children[0])
        type = infer_unevaluated_type(*callee.children[0], st, scope);
    else if (callee.kind == NodeKind::QualifiedName && callee.children.size() == 2 && callee.children[0])
        type = deep_copy(*callee.children[0]);
    while (type && (type->kind == NodeKind::ReferenceType || type->kind == NodeKind::QualifiedType
                    || type->kind == NodeKind::PointerType) && !type->children.empty()) {
        NodePtr inner = std::move(type->children.back());
        type = std::move(inner);
    }
    if (type) reduce_inferred_alias_ids(type, st);
    const Node* const named = type ? peel_type_alias_chain(type.get(), st, scope, st.instance_registry()) : nullptr;
    return !named || named == type.get() ? std::move(type) : deep_copy(*named);
}

// Asks for the instances that the class `type` and its bases still need.
bool request_class_and_bases(const Node& type, SymbolTable& st, const Scope* scope, int depth = 0) {
    NodePtr reduced = deep_copy(type);
    reduce_inferred_alias_ids(reduced, st);
    const Node* const t = peel_type_alias_chain(reduced.get(), st, scope, st.instance_registry());
    if (!t || depth > 16) return false;
    if (request_class_instance(*t, st) || request_qualifying_classes(*t, st)) return true;
    const Declaration* const cls = class_instance_for_type(*t, st, scope, st.instance_registry());
    const Node* const def = cls && !cls->is_template && !cls->template_decl_node ? cls->ast_node.get() : nullptr;
    if (!def || def->kind != NodeKind::ClassDecl) return false;
    const Scope* const inner = cls->introduced_scope ? cls->introduced_scope : scope;
    bool waits = false;
    const std::function<void(const Node&)> bases = [&](const Node& n) {
        if (n.kind == NodeKind::BaseSpec && !n.children.empty() && n.children[0])
            waits = request_class_and_bases(*n.children[0], st, inner, depth + 1) || waits;
        else if (n.kind == NodeKind::BaseSpecList || &n == def)
            for (const auto& c : n.children) if (c) bases(*c);
    };
    bases(*def);
    return waits;
}

// Asks for the class of the object `e` when it has no instance yet, or for the one
// that says what the type of `e` is: `W<int>` for `w().self()`.
bool request_class_of_object(const Node& e, SymbolTable& st, const Scope* scope) {
    NodePtr type = infer_unevaluated_type(e, st, scope);
    if (!type) {
        const Node* const inner = e.kind != NodeKind::NameRef && !e.children.empty() ? e.children[0].get() : nullptr;
        return inner && request_class_of_object(*inner, st, scope);
    }
    const Node* t = type.get();
    while ((t->kind == NodeKind::ReferenceType || t->kind == NodeKind::QualifiedType
            || t->kind == NodeKind::PointerType) && !t->children.empty() && t->children.back())
        t = t->children.back().get();
    return request_class_and_bases(*t, st, scope);
}

// The condition of the specialisation ONE call selects, with every
// template parameter it names bound ([except.spec]/13 instantiates it
// for that specialisation) — never the primary's condition;
// decide_for_call evaluates it in the template's scope:
//  - a member of a class template binds the CLASS's parameters to the
//    arguments the call names it by: the callee `C<A…>(…)` of a
//    constructor call, or the object of `obj.m(…)`;
//  - a function template binds its OWN parameters to the arguments
//    written on a non-constructor callee (`t<double>()`), or else
//    deduces them from the call's arguments ([temp.deduct.call]),
//    looked up from `call_scope`. A constructor callee's written
//    arguments are the class's, never the constructor template's
//    (#2943: `B<int>('c')` is `B<int>::B<char>`).
// Null for anything else (packs, defaults, a deduction that fails). A
// substitution that produced an ill-formed qualified name (`int::value`)
// is null too, unless `ill_formed` asks for it: then the tree is returned
// and the flag set (#2944).
NodePtr substituted_condition(const IndexedDecl& d, const Node& call,
                              const Scope* call_scope, SymbolTable& st,
                              bool* ill_formed = nullptr, const Scope** parameters = nullptr) {
    NodePtr object_class;
    const Node* spec = exception_spec_of(*d.fn);
    if (!spec || spec->children.empty() || !spec->children[0]) return nullptr;
    if (!d.class_params && !d.template_params) return nullptr;
    const Node& callee = *call.children[0];
    const bool is_ctor = d.fn->kind == NodeKind::CtorDecl || d.fn->kind == NodeKind::CtorDef;
    const Node* written = callee_template_args(callee);
    SubstitutionMap mapping;
    // The deduced packs too: `noexcept(is_nothrow_invocable_v<F, Args...>)`
    // left `Args...` unexpanded and never decided (#2872).
    SubstitutionPackMap packs;
    std::vector<NodePtr> owned;
    if (d.class_params) {
        const Node* class_args = is_ctor ? written : object_template_args(callee, d.class_name);
        // The condition of a member template, whose arguments only the call has: with those
        // of the class, unless it is specialized.
        if (!class_args && !is_ctor && d.template_params) {
            object_class = class_of_member_callee(callee, st, call_scope);
            const Node* named = object_class.get();
            if (named && (named->kind != NodeKind::TemplateId || callee_name(*named) != d.class_name))
                named = owner_base_specialization(named, d.class_name, st, call_scope, st.instance_registry(), 0, owned);
            const Declaration* const cls = named ? class_named_by(*named, st, call_scope) : nullptr;
            if (cls && st.specializations_of(cls).empty()) class_args = callee_template_args(*named);
        }
        if (!class_args || !bind_written_args(*d.class_params, *class_args, mapping)) {
            return nullptr;
        }
    }
    if (d.template_params) {
        if (written && !is_ctor) {
            if (!bind_written_args(*d.template_params, *written, mapping)) return nullptr;
        } else {
            if (!d.template_decl || call.children.size() < 2 || !call.children[1]
                || call.children[1]->kind != NodeKind::ArgList) return nullptr;
            // [temp.deduct.call]/4: a parameter that names no deducible
            // parameter of THIS template (a class template's `T` in
            // `template<class U> D(T, U)`) takes no part in deduction.
            if (!deduce_template_args(*d.template_decl, *call.children[1], st,
                                      call_scope ? call_scope : &st.root(), mapping, packs,
                                      owned, /*ignore_non_deduced_params=*/true)) {
                return nullptr;
            }
        }
    }
    SubstitutionPackMap with_own_packs;
    if (name_own_parameter_packs(*d.fn, {spec->children[0].get()}, mapping, packs, with_own_packs, owned, st))
        packs = std::move(with_own_packs);
    if (parameters)
        *parameters = parameter_scope_of_atom(*spec->children[0], mapping, packs, st, d.scope,
                                              st.scope_for(d.fn));
    SubstitutionResult sub = substitute(*spec->children[0], mapping, packs, st.target_info());
    if (!sub.tree) return nullptr;
    if (!sub.ok) {
        if (!ill_formed) return nullptr;
        *ill_formed = true;
    }
    if (parameters && *parameters && *parameters != d.scope)
        pin_parameters(*sub.tree, **parameters);
    return std::move(sub.tree);
}

// The names a template pattern's expressions depend on (#2943); see
// `extend_dependent_names` below.
using DependentNames = std::unordered_set<std::string_view>;
bool fold_noexcept_operator_rec(Node& n, const NoexceptIndex& index, SymbolTable* st,
                                const Scope* scope, bool settle, const DependentNames* dep);
bool holds_noexcept_expr(const Node& n);

// Whether the noexcept operators are folded once more after the present fold.
bool g_a_later_fold_answers = false;

}  // namespace

// Contract in fold_constants.h.
bool holds_type_trait(const Node& n) {
    if (n.kind == NodeKind::CallExpr && !n.children.empty() && n.children[0]
        && n.children[0]->kind == NodeKind::NameRef && n.children[0]->text.substr(0, 5) == "__is_") return true;
    return std::any_of(n.children.begin(), n.children.end(),
                       [](const NodePtr& c) { return c && holds_type_trait(*c); });
}

// Contract in fold_constants.h.
bool request_classes_of_objects(const Node& n, SymbolTable& st) {
    bool waits = false;
    for (const auto& c : n.children) if (c && request_classes_of_objects(*c, st)) waits = true;
    // `sizeof(Box<T>)`, which needs it complete.
    if (n.kind == NodeKind::SizeofType && !n.children.empty() && n.children[0]) {
        const Node* type = n.children[0].get();
        while ((type->kind == NodeKind::ArrayType || type->kind == NodeKind::QualifiedType || type->kind == NodeKind::ReferenceType
                || type->kind == NodeKind::ParenExpr) && !type->children.empty() && type->children[0]) type = type->children[0].get();
        return request_class_and_bases(*type, st, &st.root()) || waits;
    }
    if (n.kind != NodeKind::CallExpr || n.children.size() != 2 || !n.children[0]) return waits;
    const Node& made = *n.children[0];
    const Declaration* const of = made.kind == NodeKind::TemplateId && !made.children.empty() && made.children[0]
        ? made.children[0]->resolved_decl : nullptr;
    return (of && of->kind == DeclKind::Type && request_class_instance(made, st)) || waits;
}

namespace {

// Does an operand of `noexcept` in `n` name a member of `cls`, or `this`? `noexcept(noexcept(m()))`.
bool operand_names_a_member(const Node& n, const Scope& cls, bool in_operand = false) {
    in_operand = in_operand || n.kind == NodeKind::NoexceptExpr;
    if (in_operand && (n.kind == NodeKind::ThisExpr || (n.kind == NodeKind::NameRef && cls.find_direct(n.text)))) return true;
    return std::any_of(n.children.begin(), n.children.end(),
                       [&](const NodePtr& c) { return c && operand_names_a_member(*c, cls, in_operand); });
}

std::optional<bool> decide_for_call(const IndexedDecl& d, const Node& call,
                                    const Scope* call_scope, SymbolTable& st,
                                    const NoexceptIndex& index, bool settle, bool* later = nullptr) {
    // The scope that gives the function's parameters their substituted types.
    const Scope* in = d.scope;
    NodePtr condition = substituted_condition(d, call, call_scope, st, nullptr, &in);
    if (!condition && settle && later && !d.class_params && !d.template_params) {
        const Node* const spec = exception_spec_of(*d.fn);
        if (spec && !spec->children.empty() && spec->children[0]) condition = deep_copy(*spec->children[0]);
    }
    if (!condition) return std::nullopt;
    // The members of a class template are those of the instance, which the caller asks.
    const Scope* cls = d.class_params ? d.scope : nullptr;
    while (cls && cls->kind != ScopeKind::Class) cls = cls->parent;
    if (cls && operand_names_a_member(*condition, *cls)) return std::nullopt;
    // #2899 — a member of a specialisation the substitution produced
    // (`sizeof(typename W<long>::type)`) is read through the primary's
    // body, as `function_is_nothrow` and a substituted constraint atom
    // read it.
    overload_internal::name_types_of_condition(condition, st, in, in != d.scope);
    // #2943 — a condition over a dependent `noexcept(e)` operand
    // (`noexcept(noexcept(T()))`) waited on the pattern; with the
    // arguments substituted its operand is the selected
    // specialisation's, folded here. Bounded: a condition that asks
    // about a call of its own template nests.
    if (holds_noexcept_expr(*condition)) {
        static int depth = 0;
        if (depth >= 8) return std::nullopt;
        struct Nest {
            Nest() { ++depth; }
            ~Nest() { --depth; }
        } nest;
        auto holder = std::make_unique<Node>();
        holder->children.push_back(std::move(condition));
        fold_noexcept_operator_rec(*holder, index, &st, in, settle, nullptr);
        condition = std::move(holder->children[0]);
        if (settle && later && holds_noexcept_expr(*condition)) {   // `Throws::Later`
            *later = true;
            return std::nullopt;
        }
    }
    bool trait_waits = holds_type_trait(*condition);
    const std::optional<bool> value = evaluate_exception_condition(*condition, st, in, &trait_waits);
    // `noexcept(__is_nothrow_constructible(D))` with a base of `D` that has no
    // instance yet: the trait waits for it, and so does who asks.
    if (!value && settle && later
        && (trait_waits || (g_a_later_fold_answers && request_classes_of_objects(*condition, st)))) *later = true;
    return value;
}

struct ALaterFoldAnswers {
    const bool saved = g_a_later_fold_answers;
    explicit ALaterFoldAnswers(bool answers) { g_a_later_fold_answers = answers; }
    ~ALaterFoldAnswers() { g_a_later_fold_answers = saved; }
};

// What evaluating an operand may do, as far as the index can tell.
// `Later`: the instance of a class template says, which a later fold will find.
enum class Throws { No, Yes, Undecided, Later };

// The function type a call through an object of declared type `t` goes
// through: `t` itself, or the function type a pointer or reference to
// one names (aliases read through their pins); null for anything else.
const Node* called_function_type(const Node* t) {
    t = through_pinned_aliases(t);
    if (t && t->kind == NodeKind::FunctionType) return t;
    if (!t || (t->kind != NodeKind::PointerType && t->kind != NodeKind::ReferenceType)
        || t->children.size() != 1) {
        return nullptr;
    }
    t = through_pinned_aliases(t->children[0].get());
    return t && t->kind == NodeKind::FunctionType ? t : nullptr;
}

// The call operator of the closure object `callee` names: of its variable, whose
// type the lambda's class is, or of the name a resolved call was pinned to.
const Declaration* call_operator_of(const Node& callee, SymbolTable& st, const Scope* scope) {
    const auto usable = [](const Declaration* d) {
        // An instance is called `__lambda_0_0::operator()<long int>`.
        return d && d->kind == DeclKind::Function
            && d->name.find("operator()") != std::string_view::npos && d->ast_node
            && d->ast_node->kind == NodeKind::FuncDef;
    };
    const Declaration* const d = callee.kind == NodeKind::NameRef ? callee.resolved_decl : nullptr;
    if (usable(d)) return d;
    // `l(2)`, and `T()(2)` with a closure type `T`.
    if (d ? d->kind != DeclKind::Variable : callee.kind != NodeKind::CallExpr) return nullptr;
    const NodePtr type = infer_unevaluated_type(callee, st, scope);
    const Node* t = type.get();
    while (t && (t->kind == NodeKind::ReferenceType || t->kind == NodeKind::QualifiedType)
           && !t->children.empty()) t = t->children[0].get();
    const Declaration* const cls = t && t->kind == NodeKind::NameRef ? t->resolved_decl : nullptr;
    if (!cls || cls->name.substr(0, 9) != "__lambda_" || !cls->introduced_scope) return nullptr;
    const auto* const ops = cls->introduced_scope->find_direct("operator()");
    if (!ops) return nullptr;
    const Declaration* found = nullptr;
    for (const Declaration* o : *ops) {
        if (!usable(o) || o->is_specialization) continue;
        if (found) return nullptr;
        found = o;
    }
    return found;
}

Throws merge(Throws a, Throws b) {
    if (a == Throws::Yes || b == Throws::Yes) return Throws::Yes;
    if (a == Throws::Later || b == Throws::Later) return Throws::Later;
    if (a == Throws::Undecided || b == Throws::Undecided) return Throws::Undecided;
    return Throws::No;
}

// The number of arguments a call passes, or nullopt when a pack
// expansion hides it.
std::optional<std::size_t> call_arg_count(const Node& call) {
    if (call.children.size() < 2 || !call.children[1]
        || call.children[1]->kind != NodeKind::ArgList) return std::nullopt;
    std::size_t n = 0;
    for (const auto& a : call.children[1]->children) {
        if (!a) continue;
        if (a->kind == NodeKind::PackExpansion) return std::nullopt;
        ++n;
    }
    return n;
}

// Can `fn` take `nargs` arguments at all? A same-named overload that
// cannot is never the one called, so its specification is not the
// call's. Anything not plainly countable (a pack, an explicit object
// parameter, a declarator without a parameter list) admits.
bool arity_admits(const Node& fn, std::size_t nargs) {
    const Node* params = nullptr;
    for (const auto& c : fn.children) {
        if (c && c->kind == NodeKind::ParamList) { params = c.get(); break; }
    }
    if (!params) return fn.kind != NodeKind::LambdaExpr || nargs == 0;
    std::size_t required = 0, total = 0;
    for (const auto& p : params->children) {
        if (!p) continue;
        if (p->kind == NodeKind::VariadicEllipsis) return nargs >= required;
        if (p->kind != NodeKind::ParamDecl) return true;
        if (p->is_pack || p->keyword_id == KeywordId::This) return true;
        // `(void)`: no parameters.
        if (params->children.size() == 1 && p->children.size() == 1 && p->children[0]
            && p->children[0]->kind == NodeKind::BuiltinType && p->children[0]->text == "void") {
            return nargs == 0;
        }
        ++total;
        // (type, name, default) — an unnamed parameter keeps an empty name.
        if (p->children.size() < 3) ++required;
    }
    return nargs >= required && nargs <= total;
}

// Is the first parameter of the constructor `d` of `cls` plainly no
// initializer_list: of a builtin type or `cls` itself, a pointer, or the
// parameter `T` of a class template written with builtin arguments only?
bool first_parameter_is_no_list(const IndexedDecl& d, std::string_view cls, const Node* written) {
    const auto params = std::find_if(d.fn->children.begin(), d.fn->children.end(), [](const NodePtr& c) {
        return c && c->kind == NodeKind::ParamList; });
    if (params == d.fn->children.end()) return false;
    if ((*params)->children.empty()) return true;
    const Node* p = (*params)->children[0].get();
    if (!p || p->kind != NodeKind::ParamDecl || p->is_pack || p->children.empty()) return false;
    const Node* t = p->children[0].get();
    while (t && (t->kind == NodeKind::QualifiedType || t->kind == NodeKind::ReferenceType) && !t->children.empty())
        t = t->children[0].get();
    if (!t) return false;
    const bool of_class = t->kind == NodeKind::NameRef && d.class_params
        && std::any_of(d.class_params->children.begin(), d.class_params->children.end(), [&](const NodePtr& c) {
               return c && ast_helpers::template_param_name(*c) == t->text; });
    if (of_class && written && std::all_of(written->children.begin(), written->children.end(), [](const NodePtr& a) {
            return a && a->kind == NodeKind::BuiltinType; })) return true;
    return (t->kind == NodeKind::BuiltinType && !ast_helpers::is_auto_builtin(*t))
        || t->kind == NodeKind::PointerType || callee_name(*t) == cls;
}

// `T{a, b}` selects as `T(a, b)` does where `T` has constructors and none can
// take the list as an initializer_list ([over.match.list]/1): the list as
// arguments then, else null.
NodePtr list_as_arguments(const Node& callee, const Node& list, const NoexceptIndex& index, SymbolTable& st,
                          const Scope* scope) {
    if (list.kind != NodeKind::InitList || list.children.empty()
        || std::any_of(list.children.begin(), list.children.end(), [](const NodePtr& a) {
               return !a || a->kind == NodeKind::PackExpansion || a->kind == NodeKind::InitList
                   || a->kind == NodeKind::DesignatedInit; })) return nullptr;
    const std::string_view name = callee_name(callee);
    const auto* const named_so = index.lookup(name);
    const Declaration* const cls = named_so ? class_named_by(callee, st, scope) : nullptr;
    bool constructors = false;
    for (const IndexedDecl& d : cls ? *named_so : std::vector<IndexedDecl>{}) {
        if (!index.may_belong_to(d, *cls, name)) continue;
        if (!first_parameter_is_no_list(d, name, callee_template_args(callee))) return nullptr;
        constructors = true;
    }
    if (!constructors) return nullptr;
    NodePtr out = deep_copy(list);
    out->kind = NodeKind::ArgList;
    return out;
}

// `C(x)` for a class template `C` and an `x` of type `C<int>` makes another
// `C<int>` ([over.match.class.deduct]/1, the copy deduction candidate): that
// type, else null.
NodePtr specialization_copied(const Node& callee, const Node& args, SymbolTable& st, const Scope* scope) {
    if (args.kind != NodeKind::ArgList || args.children.size() != 1 || !args.children[0]
        || args.children[0]->kind == NodeKind::PackExpansion || callee_template_args(callee)) return nullptr;
    const Declaration* const cls = class_named_by(callee, st, scope);
    if (!cls || !cls->is_template) return nullptr;
    NodePtr type = infer_unevaluated_type(*args.children[0], st, scope);
    while (type && (type->kind == NodeKind::ReferenceType || type->kind == NodeKind::QualifiedType)
           && !type->children.empty()) type = std::move(type->children.back());
    return type && type->kind == NodeKind::TemplateId && class_named_by(*type, st, scope) == cls ? std::move(type)
                                                                                                 : nullptr;
}

// Has a parameter of `fn` after the first `given` a default argument?
bool has_default_argument(const Node& fn, std::size_t given) {
    return std::any_of(fn.children.begin(), fn.children.end(), [&](const NodePtr& list) {
        return list && list->kind == NodeKind::ParamList && list->children.size() > given && list->children.back()
            && list->children.back()->kind == NodeKind::ParamDecl && list->children.back()->children.size() > 2; });
}

// What the member function that `call` selects says in the instance of its class
// ([except.spec]/13), a base's member included: `w().f()`, `W<char>::s()` with
// `f() noexcept(sizeof(T) == 1)`. `of_templates` are the functions as written, none
// of an instance; `waits`: the class has no instance yet.
std::optional<bool> member_of_instance_nothrow(const Node& call, const Node& callee,
                                               const std::vector<IndexedDecl>& of_templates, SymbolTable& st, const Scope* scope, bool& waits) {
    std::optional<bool> of_the_pick;
    const Declaration* const fn = pick_unevaluated_callee(st, call, const_cast<Scope*>(scope), &of_the_pick).decl;
    if (fn && of_the_pick && callee.kind == NodeKind::MemberAccess) return of_the_pick;
    if (fn && fn->ast_node && !fn->is_template
        && std::none_of(of_templates.begin(), of_templates.end(), [&](const IndexedDecl& d) {
               return d.fn == fn->ast_node; })) {
        if (of_the_pick) return of_the_pick;
        bool undecided = false;
        const bool nothrow = function_is_nothrow(*fn->ast_node, st, fn->owning_scope, &undecided);
        // `noexcept(noexcept(t))` of an instance that no fold has reached: the next one reads it.
        const Node* const spec = undecided && g_a_later_fold_answers ? exception_spec_of(*fn->ast_node) : nullptr;
        waits = spec && !spec->children.empty() && spec->children[0] && holds_noexcept_expr(*spec->children[0]);
        return undecided ? std::nullopt : std::optional<bool>(nothrow);
    }
    // `Al<char>::s()` with `template <class T> using Al = W<T>;`
    if (callee.kind == NodeKind::QualifiedName && callee.children.size() == 2 && callee.children[0]) {
        NodePtr named = class_of_member_callee(callee, st, scope);
        if (named && callee_name(*named) != callee_name(*callee.children[0])) {
            const NodePtr through = deep_copy(call);
            through->children[0] = deep_copy(callee);
            through->children[0]->children[0] = std::move(named);
            return member_of_instance_nothrow(*through, *through->children[0], of_templates, st, scope, waits);
        }
    }
    if (g_a_later_fold_answers && !callee.children.empty() && callee.children[0])
        waits = callee.kind == NodeKind::MemberAccess ? request_class_of_object(*callee.children[0], st, scope)
              : callee.kind == NodeKind::QualifiedName && request_qualifying_classes(callee, st);
    return std::nullopt;
}

// `noexcept(static_cast<bool>(C<4>()))`: the condition constructs an object of a class
// template that has no instance yet. Asks for it.
bool constructed_classes_wait(const Node& n, SymbolTable& st) {
    bool waits = false;
    if (n.kind == NodeKind::CallExpr && !n.children.empty() && n.children[0]) {
        const Node* const named = peel_type_alias_chain(n.children[0].get(), st, nullptr, st.instance_registry());
        waits = named && request_class_and_bases(*named, st, &st.root());
    }
    for (const auto& c : n.children) waits = (c && constructed_classes_wait(*c, st)) || waits;
    return waits;
}

// The verdict of one call through the index. `st` is null before scopes
// exist; with it, a function template's dependent condition is decided
// for explicitly-specified template arguments.
Throws call_may_throw(const Node& call, const NoexceptIndex& index, SymbolTable* st,
                      const Scope* scope, bool settle) {
    if (call.children.empty() || !call.children[0]) return Throws::No;
    // `l(…)` / `fp(…)`: a lambda or function-pointer variable answers
    // only an unqualified call that name lookup tied to it. Before
    // scopes exist nothing is tied yet, so such a call waits. A
    // variable whose condition never gets decided — a generic lambda's
    // `noexcept(sizeof(x) < 8)`, a condition the folder cannot
    // evaluate, a pointer type naming a template parameter — is no
    // evidence either way: at settle time the call is answered as if
    // the variable were not indexed, never as "may throw".
    // `(*fp)(…)` calls what `fp(…)` calls ([expr.unary.op]/1: the
    // indirection yields the function the pointer points to; a function
    // name decays and is dereferenced back), so the indirections and
    // their parentheses are peeled before the callee is read (#2891).
    const Node* peeled = call.children[0].get();
    for (int hop = 0; peeled && hop < 8; ++hop) {
        if (peeled->kind == NodeKind::ParenExpr && peeled->children.size() == 1) {
            peeled = peeled->children[0].get();
        } else if (peeled->kind == NodeKind::UnaryOp && peeled->punct_id == PunctuatorId::Star
                   && peeled->children.size() == 1) {
            peeled = peeled->children[0].get();
        } else {
            break;
        }
    }
    if (peeled && peeled->kind == NodeKind::QualifiedType) peeled = ast_helpers::peel_cv(peeled);   // `T(x)`, T = const C
    if (!peeled) return Throws::No;
    // #3166 — `((THP)th)()` parses as an Ambiguous cast-or-parenthesis
    // that only resolve_ambiguous (after scopes) settles: it waits.
    // One it leaves (a target `W<void()>::P` it cannot classify) is read
    // as the cast when the cast's target names a function type below: a
    // type is never an expression, so the other reading cannot be the
    // program's.
    if (peeled->kind == NodeKind::Ambiguous) {
        if (!st) return Throws::Undecided;
        for (const auto& alt : peeled->children) {
            if (alt && alt->kind == NodeKind::CastExpr) {
                peeled = alt.get();
                break;
            }
        }
    }
    const Node& callee = *peeled;
    // #2891 — a call through a function type the operand spells, not a
    // name: `(*(F*)nullptr)()` with `F = void()` calls through the
    // cast's `void (*)()` (a `static_cast` / `reinterpret_cast` alike);
    // `get_fp()()` through the pointer type `get_fp` returns; and a call
    // `f()` of a variable whose declaration the index never saw (a
    // parameter of a template instance, `F f` with `F = void (*)()`),
    // through its declared type. [except.spec]/6: the type's exception
    // specification is the call's.
    NodePtr member_type;
    const Node* through_type = nullptr;
    if ((callee.kind == NodeKind::CastExpr || callee.kind == NodeKind::NamedCast)
        && !callee.children.empty()) {
        through_type = called_function_type(callee.children[0].get());
        // #3166 — a target spelled through a NAME (`(THP)th` with
        // `using THP = void (*)();`) is an alias only pins can read:
        // before them the cast waits rather than reading the callee as
        // nameless (= "cannot throw").
        if (!through_type && !st && callee.children[0]) {
            const Node* tgt = ast_helpers::peel_cv(callee.children[0].get());
            if (tgt && (tgt->kind == NodeKind::NameRef || tgt->kind == NodeKind::QualifiedName
                        || tgt->kind == NodeKind::TemplateId)) {
                return Throws::Undecided;
            }
        }
        // A member alias of a specialisation (`(W<void()>::P)th`) names
        // its type only once reduced; the reduction never guesses.
        if (!through_type && st && callee.children[0]
            && (callee.children[0]->kind == NodeKind::QualifiedName
                || callee.children[0]->kind == NodeKind::TemplateId)
            && !tree_has_dependent_name_ref(*callee.children[0])) {
            NodePtr reduced = deep_copy(*callee.children[0]);
            reduce_inferred_alias_ids(reduced, *st);
            if (const Node* ft = called_function_type(reduced.get())) {
                switch (spec_state(*ft)) {
                    case SpecState::Nothrow: return Throws::No;
                    case SpecState::Throwing: return Throws::Yes;
                    case SpecState::Undecided: return settle ? Throws::No : Throws::Undecided;
                }
            }
        }
    } else if (callee.kind == NodeKind::BinaryOp && !callee.resolved_decl
               && (callee.punct_id == PunctuatorId::DotStar
                   || callee.punct_id == PunctuatorId::ArrowStar)
               && callee.children.size() == 2 && callee.children[1]) {
        // #2872 — `(x.*pm)(…)` / `(p->*pm)(…)`: the member function type
        // `pm` points to ([except.spec]/6).
        if (!st) return Throws::Undecided;
        const NodePtr pm = infer_unevaluated_type(*callee.children[1], *st, scope);
        const Node* t = pm ? through_pinned_aliases(pm.get()) : nullptr;
        while (t && (t->kind == NodeKind::ReferenceType || t->kind == NodeKind::QualifiedType)
               && !t->children.empty()) {
            t = through_pinned_aliases(t->children[0].get());
        }
        if (t && t->kind == NodeKind::MemberPointerType && !t->children.empty()) {
            t = through_pinned_aliases(t->children[0].get());
        }
        if (!t || t->kind != NodeKind::FunctionType) {
            return settle ? Throws::No : Throws::Undecided;
        }
        switch (spec_state(*t)) {
            case SpecState::Nothrow: return Throws::No;
            case SpecState::Throwing: return Throws::Yes;
            case SpecState::Undecided: return settle ? Throws::No : Throws::Undecided;
        }
    } else if (callee.kind == NodeKind::CallExpr && !callee.children.empty()
               && callee.children[0]) {
        // Before pins nothing names the inner call's function; the
        // inner call's own specification is its operand's (below).
        if (!st) return Throws::Undecided;
        const Declaration* d = callee.children[0]->resolved_decl;
        const Node* fn = d && !d->is_template ? d->ast_node.get() : nullptr;
        if (fn && (fn->kind == NodeKind::FuncDecl || fn->kind == NodeKind::FuncDef)
            && !fn->children.empty()) {
            through_type = called_function_type(fn->children[0].get());
        }
    } else if (st && callee.kind == NodeKind::NameRef && callee.resolved_decl) {
        const Node* var = callee.resolved_decl->ast_node;
        if (var && (var->kind == NodeKind::ParamDecl || var->kind == NodeKind::VarDecl)
            && !index.variable(var) && var->children.size() >= 2) {
            through_type = called_function_type(var->children[0].get());
        }
    } else if (st && callee.kind == NodeKind::MemberAccess && !callee.is_destructor_name
               && member_access_field_decl(callee, *st, scope, st->instance_registry())) {
        // `m.p(1)` through a data member.
        member_type = infer_unevaluated_type(callee, *st, scope);
        through_type = called_function_type(member_type.get());
        if (!through_type) return Throws::No;   // An object: `expression_proven_throwing`.
    }
    if (through_type) {
        switch (spec_state(*through_type)) {
            case SpecState::Nothrow: return Throws::No;
            case SpecState::Throwing: return Throws::Yes;
            case SpecState::Undecided: return settle ? Throws::No : Throws::Undecided;
        }
    }
    // `[](int u) noexcept(C) { … }(1)`: the lambda spells it.
    if (callee.kind == NodeKind::LambdaExpr) {
        const Node* const spec = exception_spec_of(callee);
        switch (spec_state(callee)) {
            case SpecState::Nothrow: return Throws::No;
            case SpecState::Throwing: return Throws::Yes;
            case SpecState::Undecided: break;
        }
        if (!st) return Throws::Undecided;
        const std::optional<bool> value = spec && !spec->children.empty() && spec->children[0]
            ? evaluate_instance_exception_condition(*spec->children[0], *st, scope) : std::nullopt;
        if (value) return *value ? Throws::No : Throws::Yes;
        if (!settle) return Throws::Undecided;
    }
    // The closure `l` of `l(2)`: the condition of its call operator, with the
    // arguments of a template substituted.
    if (const Declaration* const op = st ? call_operator_of(callee, *st, scope) : nullptr) {
        const Node& fn = *op->ast_node;
        const Node* const spec = exception_spec_of(fn);
        switch (spec_state(fn)) {
            case SpecState::Nothrow: return Throws::No;
            case SpecState::Throwing: return Throws::Yes;
            case SpecState::Undecided: break;
        }
        std::optional<bool> value;
        if (op->is_template) {
            IndexedDecl d;
            d.fn = &fn;
            d.scope = st->scope_for(&fn);
            d.template_decl = op->template_decl_node;
            d.template_params = d.template_decl ? d.template_decl->children[0].get() : nullptr;
            value = decide_for_call(d, call, scope, *st, index, settle);
        } else if (spec && !spec->children.empty() && spec->children[0]) {
            value = evaluate_instance_exception_condition(*spec->children[0], *st,
                                                          st->scope_for(&fn));
        }
        if (value) return *value ? Throws::No : Throws::Yes;
        if (!settle) return Throws::Undecided;
    }
    if (callee.kind == NodeKind::NameRef && index.names_variable(callee.text)) {
        if (!st) return Throws::Undecided;
        const Declaration* v = callee.resolved_decl;
        if (const IndexedDecl* d = v ? index.variable(v->ast_node) : nullptr) {
            switch (spec_state(*d->fn)) {
                case SpecState::Nothrow: return Throws::No;
                case SpecState::Throwing: return Throws::Yes;
                case SpecState::Undecided:
                    if (!settle) return Throws::Undecided;
                    break;
            }
        }
    }
    const std::string_view name = callee_name(callee);
    // `f(1)` of an object `f` calls no function of that name, wherever one is declared:
    // `expression_proven_throwing` reads the operator function.
    if ((callee.kind == NodeKind::NameRef || callee.kind == NodeKind::QualifiedName) && index.lookup(name)) {
        if (!st && index.names_object(name)) return Throws::Undecided;
        const Declaration* const named = callee.resolved_decl || callee.kind == NodeKind::NameRef
                || callee.children.empty() || !callee.children.back()
            ? callee.resolved_decl : callee.children.back()->resolved_decl;
        if (st && named && named->kind == DeclKind::Variable) return Throws::No;
    }
    // So of `x.f(1)` with a data member `f`.
    if (callee.kind == NodeKind::MemberAccess && index.lookup(name)) {
        if (!st && index.names_object(name)) return Throws::Undecided;
        if (st && callee_is_object(*st, callee, scope)) return Throws::No;
    }
    if (callee.kind == NodeKind::MemberAccess && callee.is_destructor_name) {
        if (!st) return Throws::Undecided;
        const NodePtr type = destroyed_type(callee, *st, scope);
        // For the instance of a class template that is a base or a member, or the class itself.
        bool waits = false;
        const std::optional<bool> nothrow = type ? destructor_callable(*type, *st, scope, true, &waits) : std::nullopt;
        if (nothrow == false) return Throws::Yes;
        if ((waits || !nothrow) && type && g_a_later_fold_answers) return settle ? Throws::Later : Throws::Undecided;
        return nothrow || settle ? Throws::No : Throws::Undecided;
    }
    if (name.empty()) return Throws::No;
    // `T(x)`: the constructor that the arguments select. That of `T()` may be implicit, or
    // defaulted on its first declaration: what the constructors of the bases and members and
    // the initializers do ([except.spec]/7).
    bool waits = false;   // for the instance of a class template
    if (call.children.size() == 2 && call.children[1]
        && (callee.kind == NodeKind::NameRef || callee.kind == NodeKind::QualifiedName
            || callee.kind == NodeKind::TemplateId)) {
        if (!st && (call.children[1]->children.empty() || call.children[1]->kind == NodeKind::InitList)
            && index.names_class_without_specification(name)) return Throws::Undecided;
        // One argument may be an object of the class: the implicit constructors that take it, or none
        // for a prvalue, are not in the index.
        const auto* const named = !st && call.children[1]->children.size() == 1 ? index.lookup(name) : nullptr;
        if (named && std::any_of(named->begin(), named->end(), [](const IndexedDecl& d) {
                return d.fn->kind == NodeKind::CtorDecl || d.fn->kind == NodeKind::CtorDef; })) return Throws::Undecided;
        const NodePtr in_parens = st ? list_as_arguments(callee, *call.children[1], index, *st, scope) : nullptr;
        const NodePtr deduced = st ? specialization_copied(callee, *call.children[1], *st, scope) : nullptr;
        // `Box(1)`: the class is deduced later, and with it what its constructor says.
        if (st && !deduced && is_undeduced_class(callee, scope) && (!settle || g_a_later_fold_answers))
            return settle ? Throws::Later : Throws::Undecided;
        const std::optional<bool> nothrow = st
            ? construction_nothrow(deduced ? *deduced : callee, in_parens ? *in_parens : *call.children[1], *st, scope,
                                   &waits)
            : std::nullopt;
        if (nothrow) return *nothrow ? Throws::No : Throws::Yes;
        const Node* const head = callee.kind == NodeKind::TemplateId && !callee.children.empty()
            ? callee.children[0].get() : &callee;
        const bool of_function = head && head->resolved_decl && head->resolved_decl->kind == DeclKind::Function;
        if (waits && (!settle || (g_a_later_fold_answers && !of_function && call.children[1]->children.size() == 1)))
            return settle ? Throws::Later : Throws::Undecided;
        if (waits && (call.children[1]->children.empty() || call.children[1]->kind == NodeKind::InitList)) {
            // The constructors this class declares, not those of a namesake.
            const auto* const constructors = index.lookup(name);
            const Declaration* const cls = constructors ? class_named_by(callee, *st, scope) : nullptr;
            bool declared = false, defaulted = false;
            for (const IndexedDecl& d : constructors ? *constructors : std::vector<IndexedDecl>{}) {
                if (cls && !index.may_belong_to(d, *cls, name)) continue;
                declared = true;
                defaulted = defaulted || (d.fn->is_defaulted && !exception_spec_of(*d.fn) && !d.fn->is_noexcept
                                          && arity_admits(*d.fn, 0));
            }
            if (!declared || defaulted) return Throws::Later;
        }
    }
    const auto* indexed = index.lookup(name);
    if (!indexed) return Throws::No;
    // #2872 — `std::invoke(…)` names a namespace member, so a class's
    // member function `invoke` elsewhere in the TU is no candidate.
    std::vector<IndexedDecl> non_members;
    const std::vector<IndexedDecl>* decls = indexed;
    if (callee.kind == NodeKind::QualifiedName && callee.children.size() >= 2) {
        const Node* q = callee.children[callee.children.size() - 2].get();
        const Declaration* ns = q ? q->resolved_decl : nullptr;
        if (!ns && q && q->kind == NodeKind::NameRef && st && scope
            && callee.children.size() == 2) {
            LookupRequest req;
            req.path = {q->text};
            req.from_scope = const_cast<Scope*>(scope);
            req.kind = LookupKind::Ordinary;
            const LookupResult res = ::lookup(*st, req);
            if (!res.is_ambiguous && !res.candidates.empty()) ns = res.candidates.front();
        }
        if (ns && ns->kind == DeclKind::Namespace) {
            for (const IndexedDecl& d : *indexed) {
                if (!d.in_class) non_members.push_back(d);
            }
            decls = &non_members;
        } else if (!st && !ns) {
            // Before pins the qualifier may name either.
            bool member = false, other = false;
            for (const IndexedDecl& d : *indexed) (d.in_class ? member : other) = true;
            if (member && other) return Throws::Undecided;
        }
    }
    if (const Declaration* cls = st ? class_named_by(callee, *st, scope) : nullptr) {
        std::vector<IndexedDecl> own;
        for (const IndexedDecl& d : *decls)
            if (index.may_belong_to(d, *cls, name)) own.push_back(d);
        non_members = std::move(own);
        decls = &non_members;
    }
    std::optional<std::size_t> nargs = call_arg_count(call);
    // #3166 — empty braces value-initialise through a default
    // constructor when the class has one ([dcl.init.list]/3.5): `T{}`
    // is then the zero-argument call `T()`. Without one (an
    // initializer-list constructor, an aggregate) every candidate stays.
    if (!nargs && call.children.size() == 2 && call.children[1]
        && call.children[1]->kind == NodeKind::InitList && call.children[1]->children.empty()) {
        for (const IndexedDecl& d : *decls) {
            if (arity_admits(*d.fn, 0)) nargs = 0;
        }
    }
    // #3166 — with no argument every viable candidate's conversion
    // sequences are equal, so a non-template one is better than any
    // template specialisation ([over.match.best.general]/2.4): `V()`
    // beside `template<class... A> V(A&&...)` calls the default
    // constructor, and the template's specification is not the call's.
    bool zero_arg_non_template = false;
    if (nargs && *nargs == 0) {
        for (const IndexedDecl& d : *decls) {
            if (!d.template_params && arity_admits(*d.fn, 0)) zero_arg_non_template = true;
        }
    }
    if (!st && classes_disagree(index, name, *decls, [&](const IndexedDecl& d) {
            return (!nargs || arity_admits(*d.fn, *nargs)) && spec_state(*d.fn) != SpecState::Nothrow;
        })) return Throws::Undecided;
    // Candidates that disagree: the specification is that of the function the
    // call selects (`x.go()` never calls another class's `go`).
    const Declaration* selected = nullptr;
    {
        std::optional<SpecState> first;
        bool disagree = false;
        for (const IndexedDecl& d : *decls) {
            if (nargs && !arity_admits(*d.fn, *nargs)) continue;
            const SpecState state = spec_state(*d.fn);
            // Two conditions are the same only in name.
            if (first && (*first != state || state == SpecState::Undecided)) disagree = true;
            first = state;
        }
        const bool by_name = callee.kind == NodeKind::MemberAccess
            || callee.kind == NodeKind::NameRef || callee.kind == NodeKind::QualifiedName
            || callee.kind == NodeKind::TemplateId;
        if (disagree && by_name) {
            if (!st) return Throws::Undecided;
            selected = pick_unevaluated_callee(*st, call, const_cast<Scope*>(scope)).decl;
            const Node* const object = callee.kind == NodeKind::MemberAccess ? callee.children[0].get() : nullptr;
            const auto has_no_type = [&](const Node& e) {   // `t.m()` for a member `T t` of the template
                const NodePtr type = infer_unevaluated_type(e, *st, scope);
                return !type || tree_has_dependent_name_ref(*type);
            };
            if (!selected && (waits || (g_a_later_fold_answers && object
                                        && (request_class_of_object(*object, *st, scope) || has_no_type(*object)))))
                return Throws::Later;
        }
    }
    if (selected && selected->ast_node
        && std::none_of(decls->begin(), decls->end(), [&](const IndexedDecl& d) {
               return d.fn == selected->ast_node;
           })) {
        // A member of an instance, which the index does not hold.
        switch (spec_state(*selected->ast_node)) {
            case SpecState::Nothrow: return Throws::No;
            case SpecState::Throwing: return Throws::Yes;
            case SpecState::Undecided: {
                bool undecided = false;
                const bool nothrow = function_is_nothrow(*selected->ast_node, *st, selected->owning_scope, &undecided);
                if (!undecided) return nothrow ? Throws::No : Throws::Yes;
                selected = nullptr;
            }
        }
    }
    // The object is of a class template specialisation that is no instance
    // yet: the template's own members are the candidates.
    std::string_view object_template;
    if (st && !selected && callee.kind == NodeKind::MemberAccess && callee.children.size() == 2
        && callee.children[0]) {
        const NodePtr type = infer_unevaluated_type(*callee.children[0], *st, scope);
        const Node* t = through_pinned_aliases(type.get());
        while (t && (t->kind == NodeKind::ReferenceType || t->kind == NodeKind::QualifiedType
                     || t->kind == NodeKind::PointerType) && !t->children.empty())
            t = through_pinned_aliases(t->children.back().get());
        if (t && t->kind == NodeKind::TemplateId) {
            const std::string_view head = callee_name(*t);
            for (const IndexedDecl& d : *decls)
                if (d.class_params && d.class_name == head) object_template = head;
            // The members of a specialization are others.
            const Declaration* const cls = class_named_by(*t, *st, scope);
            if (cls && g_a_later_fold_answers && !st->specializations_of(cls).empty() && request_class_instance(*t, *st))
                return Throws::Later;
        }
    }
    Throws out = Throws::No;
    for (const IndexedDecl& d : *decls) {
        if (selected && d.fn != selected->ast_node) continue;
        if (!object_template.empty() && d.class_name != object_template) continue;
        if (nargs && !arity_admits(*d.fn, *nargs)) continue;
        if (zero_arg_non_template && d.template_params) continue;
        switch (spec_state(*d.fn)) {
            case SpecState::Nothrow:
                // `W<int>::f()`: the instance says what the default arguments of `f` are.
                if (st && d.class_params && nargs && has_default_argument(*d.fn, *nargs)) {
                    bool no_instance = false;
                    const auto own = member_of_instance_nothrow(call, callee, *indexed, *st, scope, no_instance);
                    if (own == false) return Throws::Yes;
                    if (!own && no_instance) out = merge(out, Throws::Later);
                }
                break;
            case SpecState::Throwing:
                return Throws::Yes;
            case SpecState::Undecided: {
                std::optional<bool> v;
                bool later = false;
                if (st) v = decide_for_call(d, call, scope, *st, index, settle, &later);
                // `f<X>(1)`: the arguments that are written and those that are deduced.
                if (!v && st && d.template_params && callee_template_args(callee)) {
                    std::optional<bool> of_the_pick;
                    if (pick_unevaluated_callee(*st, call, const_cast<Scope*>(scope), &of_the_pick).decl && of_the_pick)
                        return *of_the_pick ? Throws::No : Throws::Yes;
                }
                if (!v && st && d.in_class) {
                    bool no_instance = false;
                    if (const auto own = member_of_instance_nothrow(call, callee, *indexed, *st, scope, no_instance))
                        return *own ? Throws::No : Throws::Yes;
                    later = later || no_instance;
                }
                if (!v && !later && st && g_a_later_fold_answers)
                    if (const Node* const spec = exception_spec_of(*d.fn))
                        later = constructed_classes_wait(*spec, *st);
                if (!v) {
                    out = merge(out, later ? Throws::Later : Throws::Undecided);
                } else if (!*v) {
                    return Throws::Yes;
                }
                break;
            }
        }
    }
    return out;
}

// The class a function's declared return type names BY VALUE (cv
// peeled; a reference, a pointer, `auto` or a builtin names none).
std::string_view returned_class_name(const Node& fn) {
    if (fn.kind != NodeKind::FuncDecl && fn.kind != NodeKind::FuncDef) return {};
    const Node* t = fn.children.empty() ? nullptr : fn.children[0].get();
    while (t && t->kind == NodeKind::QualifiedType && !t->children.empty()) {
        t = t->children.back().get();
    }
    return t ? callee_name(*t) : std::string_view{};
}

// #2890 — [except.spec]/6: a full-expression that creates a class
// temporary invokes its destructor, so `noexcept(E{})`, `noexcept(E())`
// and `noexcept(mk())` with `E mk()` are potentially-throwing when E's
// destructor is. A call names such a temporary when its callee names a
// class with an indexed destructor (a constructor call), or a function
// whose declared return type names one by value. A destructor without
// a written exception specification is non-throwing ([except.spec]/8 —
// the subobjects' destructors are not consulted, the one-sided side);
// an undecided condition waits, and at settle time is no evidence.
Throws temporary_destructor_may_throw(const Node& call, const NoexceptIndex& index,
                                      SymbolTable* st, const Scope* scope, bool settle) {
    if (call.children.empty() || !call.children[0]) return Throws::No;
    if (ast_helpers::peel_parens(call.children[0].get())->is_destructor_name) return Throws::No;   // `x.~T()` makes none
    const std::string_view name = callee_name(*call.children[0]);
    if (name.empty()) return Throws::No;
    // Two classes may have the name; the type of the call says which one is meant.
    const NodePtr type = st ? infer_unevaluated_type(call, *st, scope) : nullptr;
    if (type && type->kind != NodeKind::ReferenceType && !tree_has_dependent_name_ref(*type)) {
        bool waits = false;   // for the instance of a class template: this one, a base or a member
        std::optional<bool> nothrow;
        if (class_instance_for_type(*type, *st, scope, st->instance_registry())) {
            nothrow = destructor_callable(*type, *st, scope, /*nothrow=*/true, &waits);
        } else if (g_a_later_fold_answers) {
            const Node* const named = peel_type_alias_chain(type.get(), *st, scope, st->instance_registry());
            waits = named && named->kind == NodeKind::TemplateId && request_class_instance(*named, *st);
        }
        if (nothrow == false) return Throws::Yes;
        if (waits && g_a_later_fold_answers) return settle ? Throws::Later : Throws::Undecided;
        if (nothrow) return Throws::No;
    }
    // With what names the class, and where.
    struct Destroyed { std::string_view name; const Node* written; const Scope* scope; };
    std::vector<Destroyed> classes;
    if (!st && index.names_class_with_subobjects(name)) return Throws::Undecided;
    if (index.destructors(name)) classes.push_back({name, call.children[0].get(), scope});
    if (const auto* decls = index.lookup(name)) {
        const std::optional<std::size_t> nargs = call_arg_count(call);
        for (const IndexedDecl& d : *decls) {
            if (nargs && !arity_admits(*d.fn, *nargs)) continue;
            const std::string_view r = returned_class_name(*d.fn);
            if (!st && index.names_class_with_subobjects(r)) return Throws::Undecided;
            if (!r.empty() && index.destructors(r)) classes.push_back({r, d.fn->children[0].get(), d.scope});
        }
    }
    Throws out = Throws::No;
    for (const Destroyed& c : classes) {
        const std::vector<IndexedDecl>& all = *index.destructors(c.name);
        const Node* written = c.written;
        while (written && written->kind == NodeKind::QualifiedType && !written->children.empty())
            written = written->children.back().get();
        const Declaration* cls = st && written ? class_named_by(*written, *st, c.scope) : nullptr;
        for (const IndexedDecl& d : all) {
            if (cls && !index.may_belong_to(d, *cls, c.name)) continue;
            const Node* spec = exception_spec_of(*d.fn);
            if (!spec || d.fn->is_noexcept || spec->keyword_id == KeywordId::True) continue;
            if (spec->keyword_id == KeywordId::False && st) return Throws::Yes;
            if (!settle) out = Throws::Undecided;
        }
    }
    return out;
}

// `new T` calls an allocation function, `operator new(std::size_t)` where nothing else is declared,
// and `new (p) T(x)` the one that takes `p`; then a constructor ([expr.new]).
Throws new_may_throw(const Node& n, SymbolTable* st, const Scope* scope, bool settle) {
    const std::size_t at = n.is_pack ? 1 : 0;   // the placement arguments
    if (n.children.size() <= at || !n.children[at]) return Throws::No;
    const Node* type = st ? peel_type_alias_chain(n.children[at].get(), *st, scope, st->instance_registry())
                          : n.children[at].get();
    while (type && (type->kind == NodeKind::ArrayType || type->kind == NodeKind::QualifiedType)
           && !type->children.empty()) type = type->children[0].get();
    if (!type) return Throws::No;
    if (!n.is_pack && (type->kind == NodeKind::PointerType || type->kind == NodeKind::MemberPointerType
                       || (type->kind == NodeKind::BuiltinType && type->keyword_id != KeywordId::Auto))) return Throws::Yes;
    if (!st) return Throws::Undecided;   // The pass before the symbol table.
    // `new W<int>`: nothing has made the class yet, which may declare an operator of its own.
    if (g_a_later_fold_answers && !class_decl_for_type(*type, *st, scope, st->instance_registry())
        && request_class_and_bases(*type, *st, scope)) return Throws::Later;
    bool waits = false;
    if (new_nothrow(n, *st, scope, &waits) == false) return Throws::Yes;
    if (waits && g_a_later_fold_answers) return settle ? Throws::Later : Throws::Undecided;
    return Throws::No;
}

// `delete p` calls the destructor of the object ([expr.delete]/6).
Throws delete_may_throw(const Node& n, SymbolTable* st, const Scope* scope, bool settle) {
    if (n.children.empty() || !n.children[0]) return Throws::No;
    if (!st) return Throws::Undecided;
    const NodePtr type = infer_unevaluated_type(*n.children[0], *st, scope);
    const auto named = [&](const Node* t) {
        for (int hop = 0; t && hop < 16; ++hop) {
            t = peel_type_alias_chain(t, *st, scope, st->instance_registry());
            if (!t || (t->kind != NodeKind::ReferenceType && t->kind != NodeKind::QualifiedType
                       && t->kind != NodeKind::ArrayType) || t->children.empty()) break;
            t = t->children[0].get();
        }
        return t;
    };
    const Node* const pointer = named(type.get());
    const Node* const object = pointer && pointer->kind == NodeKind::PointerType && !pointer->children.empty()
        ? named(pointer->children[0].get()) : nullptr;
    if (!object) return Throws::No;
    // `delete` of a `W<int>*`: nothing has made the class yet.
    bool waits = g_a_later_fold_answers && object->kind == NodeKind::TemplateId
        && !class_instance_for_type(*object, *st, scope, st->instance_registry()) && request_class_and_bases(*object, *st, scope);
    const std::optional<bool> nothrow = waits ? std::nullopt : destructor_callable(*object, *st, scope, true, &waits);
    if (nothrow == false) return Throws::Yes;
    if (waits && g_a_later_fold_answers) return settle ? Throws::Later : Throws::Undecided;
    return Throws::No;
}

// Does evaluating `n` have a potentially-throwing step we can prove?
// One-sided by construction: only evidence answers Yes.
Throws operand_may_throw(const Node& n, const NoexceptIndex& index, SymbolTable* st,
                         const Scope* scope, bool settle) {
    if (st) {
        if (const Scope* s = st->scope_for(&n)) scope = s;
    }
    switch (n.kind) {
        case NodeKind::ThrowExpr:
            // `noexcept(throw 1)` is false even though the throw is
            // never evaluated — the operand is unevaluated, but the
            // exception specification still counts it.
            return Throws::Yes;
        case NodeKind::LambdaExpr:
            // Building a closure doesn't run its body.
        case NodeKind::NoexceptExpr:
        case NodeKind::SizeofExpr:
        case NodeKind::SizeofType:
        case NodeKind::DecltypeExpr:
        case NodeKind::RequiresExpr:
        case NodeKind::TemplateArgList:
            // Unevaluated operands and constants contribute nothing.
            return Throws::No;
        default:
            break;
    }
    Throws out = Throws::No;
    // `decltype(X(t))(t)` calls what `X<int>(t)` calls: the type says which constructor.
    if ((n.kind == NodeKind::CallExpr || n.kind == NodeKind::CastExpr || n.kind == NodeKind::NamedCast) && n.children.size() == 2
        && n.children[0] && n.children[0]->kind == NodeKind::DecltypeExpr) {
        if (!st) return Throws::Undecided;
        bool unknown = false;
        if (const NodePtr read = with_type_of_decltype(n, *st, scope, unknown)) return operand_may_throw(*read, index, st, scope, settle);
        if (unknown && !settle) return Throws::Undecided;
        if (unknown && g_a_later_fold_answers) out = Throws::Later;
    }
    if (n.kind == NodeKind::CallExpr) {
        out = merge(out, merge(call_may_throw(n, index, st, scope, settle),
                               temporary_destructor_may_throw(n, index, st, scope, settle)));
    }
    if (n.kind == NodeKind::NewExpr) out = new_may_throw(n, st, scope, settle);
    if (n.kind == NodeKind::DeleteExpr) out = delete_may_throw(n, st, scope, settle);
    if (out == Throws::Yes) return out;
    for (const auto& c : n.children) {
        if (!c) continue;
        out = merge(out, operand_may_throw(*c, index, st, scope, settle));
        if (out == Throws::Yes) return out;
    }
    return out;
}

// Does `n` hold an operator, a cast or a call that calls a function when an operand, an
// argument or the object `b` of `b()` is of class type?
bool calls_by_type(const Node& n, const NoexceptIndex& index) {
    switch (n.kind) {
    case NodeKind::LambdaExpr: case NodeKind::NoexceptExpr: case NodeKind::SizeofExpr: case NodeKind::SizeofType:
    case NodeKind::DecltypeExpr:
        return false;
    case NodeKind::MemberAccess:
        if (n.punct_id == PunctuatorId::Arrow && !n.children.empty() && n.children[0]
            && n.children[0]->kind != NodeKind::ThisExpr) return true;
        break;
    case NodeKind::BinaryOp: case NodeKind::UnaryOp: case NodeKind::PostfixUnaryOp: case NodeKind::SubscriptExpr:
    case NodeKind::CastExpr: case NodeKind::NamedCast: case NodeKind::CommaExpr: case NodeKind::TernaryExpr:
    case NodeKind::ArgList: case NodeKind::InitList:
        // `(const X&)1` makes an object.
        if (n.kind == NodeKind::CastExpr || n.kind == NodeKind::NamedCast) {
            const Node* to = n.children.empty() ? nullptr : n.children[0].get();
            while (to && (to->kind == NodeKind::ReferenceType || to->kind == NodeKind::QualifiedType))
                to = to->children.empty() ? nullptr : to->children[0].get();
            if (to && (to->kind == NodeKind::NameRef || to->kind == NodeKind::QualifiedName
                       || to->kind == NodeKind::TemplateId)) return true;
        }
        if (std::any_of(n.children.begin(), n.children.end(), [](const NodePtr& child) {
                const Node* const c = child ? ast_helpers::peel_parens(child.get()) : nullptr;
                return c && (c->kind == NodeKind::NameRef || c->kind == NodeKind::QualifiedName
                             || c->kind == NodeKind::CallExpr || c->kind == NodeKind::MemberAccess
                             || c->kind == NodeKind::TemplateId
                             || (c->kind == NodeKind::UnaryOp && c->punct_id == PunctuatorId::Star)); })) return true;
        break;
    case NodeKind::CallExpr:
        if (n.children.size() != 2 || !n.children[0] || !n.children[1]
            || n.children[0]->kind == NodeKind::LambdaExpr) break;
        if (!n.children[1]->children.empty()) return true;
        if (const auto* const named = index.lookup(callee_name(*ast_helpers::peel_parens(n.children[0].get())))) {
            // `f()` evaluates the default arguments of `f`.
            if (std::any_of(named->begin(), named->end(), [](const IndexedDecl& d) {
                    return has_default_argument(*d.fn, 0); })) return true;
            break;
        }
        return true;
    default:
        break;
    }
    return std::any_of(n.children.begin(), n.children.end(),
                       [&](const NodePtr& c) { return c && calls_by_type(*c, index); });
}

// `w() + 1`, `w()(1)`: an operand is of a class template that has no instance yet, and the
// class says which operator function this calls. Asks for that instance.
bool operator_waits_for_a_class(const Node& e, const NoexceptIndex& index, SymbolTable& st, const Scope* scope) {
    switch (e.kind) {
        case NodeKind::LambdaExpr: case NodeKind::NoexceptExpr: case NodeKind::SizeofExpr: case NodeKind::SizeofType:
        case NodeKind::DecltypeExpr: case NodeKind::RequiresExpr: case NodeKind::TemplateArgList:
            return false;
        default:
            break;
    }
    const bool of_operator = e.kind == NodeKind::BinaryOp || e.kind == NodeKind::UnaryOp || e.kind == NodeKind::PostfixUnaryOp
        || e.kind == NodeKind::SubscriptExpr;
    const Node* const callee = e.kind == NodeKind::CallExpr && !e.children.empty() && e.children[0]
        ? ast_helpers::peel_parens(e.children[0].get()) : nullptr;
    bool waits = false;
    const auto operand = [&](const Node& x) { waits = request_class_of_object(x, st, scope) || waits; };
    if (callee && callee_is_object(st, *callee, scope)) operand(*callee);
    // `x.o(1)`: no function is called so, `o` is a data member.
    else if (callee && callee->kind == NodeKind::MemberAccess && !callee->is_destructor_name && !callee->children.empty()
             && callee->children[0] && !index.lookup(callee_name(*callee))) operand(*callee->children[0]);
    for (const auto& c : e.children) {
        if (!c) continue;
        if (of_operator) operand(*c);
        waits = operator_waits_for_a_class(*c, index, st, scope) || waits;
    }
    return waits;
}

// The value of `noexcept(operand)`, or nullopt while it waits on an
// undecided specification. `settle` turns that wait into `false`: the
// answer a condition nobody could evaluate has always given (it reads
// as "may throw", the conservative side for move_if_noexcept and
// friends).
std::optional<bool> noexcept_value(const Node& noexcept_expr,
                                   const NoexceptIndex& index,
                                   SymbolTable* st, const Scope* scope, bool settle) {
    if (noexcept_expr.children.empty() || !noexcept_expr.children[0]) return true;
    Throws t = operand_may_throw(*noexcept_expr.children[0], index, st, scope, settle);
    // An operator, a conversion or a constructor may be a function: the types say which.
    if (t == Throws::No && !st && calls_by_type(*noexcept_expr.children[0], index)) t = Throws::Undecided;
    if (t == Throws::No && st) {
        const Scope* const at = st->scope_for(noexcept_expr.children[0].get());
        const long waited_before = class_requests_waited_for();
        if (expression_proven_throwing(*noexcept_expr.children[0], *st, at ? at : scope, at ? at : scope))
            t = Throws::Yes;
        else if (!settle || g_a_later_fold_answers) {
            if (class_requests_waited_for() != waited_before
                || operator_waits_for_a_class(*noexcept_expr.children[0], index, *st, at ? at : scope)) t = Throws::Later;
        }
    }
    if (t == Throws::Later) return std::nullopt;
    if (t == Throws::Undecided) {
        if (!settle) return std::nullopt;
        return false;
    }
    return t == Throws::No;
}

NodePtr make_bool_for(const Node& at, bool value) {
    auto b = std::make_unique<Node>();
    b->kind = NodeKind::BoolLit;
    b->keyword_id = value ? KeywordId::True : KeywordId::False;
    b->int_value = value ? 1 : 0;
    b->start_loc = at.start_loc;
    b->end_loc = at.end_loc;
    return b;
}

bool mentions_dependent_name(const Node& n, const DependentNames& names) {
    if (n.kind == NodeKind::ThisExpr) return true;   // [temp.dep.expr]/2
    if (n.kind == NodeKind::NameRef && names.count(n.text) != 0) return true;
    for (const auto& c : n.children) {
        if (c && mentions_dependent_name(*c, names)) return true;
    }
    return false;
}

// A variable, parameter or data member declared with a dependent type
// or initializer ([temp.dep.expr]/3) — in document order, so a chain
// (`auto g = f;` after `F f`) is followed. And a function whose exception
// specification is: `int m() noexcept(sizeof(T) == 1);`.
void collect_dependent_declarations(const Node& n, DependentNames& names) {
    if (const Node* const spec = exception_spec_of(n); spec && mentions_dependent_name(*spec, names))
        if (const std::string_view name = NoexceptIndex::declared_name(n); !name.empty()) names.insert(name);
    if ((n.kind == NodeKind::VarDecl || n.kind == NodeKind::ParamDecl)
        && n.children.size() >= 2 && n.children[1]
        && n.children[1]->kind == NodeKind::NameRef) {
        for (std::size_t i = 0; i < n.children.size(); ++i) {
            if (i == 1 || !n.children[i]) continue;
            if (mentions_dependent_name(*n.children[i], names)) {
                names.insert(n.children[1]->text);
                break;
            }
        }
    }
    for (const auto& c : n.children) {
        if (c) collect_dependent_declarations(*c, names);
    }
}

// #2943 — [temp.dep.constexpr]/3: `noexcept(e)` is value-dependent when
// `e` is type- or value-dependent, and its value is that of each
// specialisation, not of the pattern. The names inside the template
// `tdecl` such an operand reaches: the template parameters, and what
// is declared in terms of them. Leaf names, so this over-approximates:
// an operand that only shares a spelling with one is folded on the
// instance all the same (`fold_noexcept_operator_in_instances`).
DependentNames extend_dependent_names(const Node& tdecl, const DependentNames* outer) {
    DependentNames names;
    if (outer) names = *outer;
    if (!tdecl.children.empty() && tdecl.children[0]
        && tdecl.children[0]->kind == NodeKind::TemplateParamList) {
        for (const auto& p : tdecl.children[0]->children) {
            if (!p) continue;
            for (const auto& c : p->children) {
                if (c && c->kind == NodeKind::NameRef) names.insert(c->text);
            }
        }
    }
    collect_dependent_declarations(tdecl, names);
    return names;
}

// A placeholder `auto` anywhere in a parameter's type (`auto`,
// `const auto&`, `auto&&`, `auto*`).
bool mentions_auto(const Node& t) {
    if (ast_helpers::is_auto_builtin(t) || t.kind == NodeKind::ConstrainedAutoType
        || (t.kind == NodeKind::BuiltinType && t.text == "auto")) {
        return true;
    }
    for (const auto& c : t.children) {
        if (c && mentions_auto(*c)) return true;
    }
    return false;
}

}  // namespace

// See fold_constants.h.
bool is_generic_lambda(const Node& lambda) {
    for (const auto& c : lambda.children) {
        if (!c) continue;
        if (c->kind == NodeKind::TemplateParamList) return true;
        if (c->kind != NodeKind::ParamList) continue;
        for (const auto& p : c->children) {
            if (p && p->kind == NodeKind::ParamDecl && !p->children.empty()
                && p->children[0] && mentions_auto(*p->children[0])) {
                return true;
            }
        }
    }
    return false;
}

namespace {

// Replace each decidable NoexceptExpr under `n` with its BoolLit.
// Returns true when anything changed. `dep` names what the enclosing
// template patterns' operands depend on (null outside every template):
// such an operand is left for the instances.
bool fold_noexcept_operator_rec(Node& n, const NoexceptIndex& index,
                                SymbolTable* st, const Scope* scope, bool settle,
                                const DependentNames* dep) {
    if (st) {
        if (const Scope* s = st->scope_for(&n)) scope = s;
    }
    bool changed = false;
    for (auto& slot : n.children) {
        if (!slot) continue;
        if (slot->kind == NodeKind::NoexceptExpr) {
            if (dep && !slot->children.empty() && slot->children[0]
                && mentions_dependent_name(*slot->children[0], *dep)) {
                continue;
            }
            if (const auto v = noexcept_value(*slot, index, st, scope, settle)) {
                slot = make_bool_for(*slot, *v);
                changed = true;
                continue;
            }
        }
        if (slot->kind == NodeKind::LambdaExpr && is_generic_lambda(*slot)) {
            // #3166 — a generic lambda's call operator is a template
            // ([expr.prim.lambda.closure]/3): an operand naming an
            // `auto` parameter is each specialisation's, as in a
            // TemplateDecl.
            if (!holds_noexcept_expr(*slot)) continue;
            DependentNames inner;
            if (dep) inner = *dep;
            for (const auto& c : slot->children) {
                if (!c) continue;
                if (c->kind == NodeKind::TemplateParamList) {
                    for (const auto& p : c->children) {
                        if (!p) continue;
                        for (const auto& pc : p->children) {
                            if (pc && pc->kind == NodeKind::NameRef) inner.insert(pc->text);
                        }
                    }
                } else if (c->kind == NodeKind::ParamList) {
                    for (const auto& p : c->children) {
                        if (p && p->kind == NodeKind::ParamDecl && p->children.size() >= 2
                            && p->children[0] && p->children[1]
                            && p->children[1]->kind == NodeKind::NameRef
                            && mentions_auto(*p->children[0])) {
                            inner.insert(p->children[1]->text);
                        }
                    }
                }
            }
            collect_dependent_declarations(*slot, inner);
            if (fold_noexcept_operator_rec(*slot, index, st, scope, settle, &inner)) {
                changed = true;
            }
            continue;
        }
        if (slot->kind == NodeKind::TemplateDecl) {
            if (!holds_noexcept_expr(*slot)) continue;
            const DependentNames inner = extend_dependent_names(*slot, dep);
            if (fold_noexcept_operator_rec(*slot, index, st, scope, settle, &inner)) {
                changed = true;
            }
            continue;
        }
        if (fold_noexcept_operator_rec(*slot, index, st, scope, settle, dep)) changed = true;
    }
    return changed;
}

bool holds_noexcept_expr(const Node& n) {
    if (n.kind == NodeKind::NoexceptExpr) return true;
    for (const auto& c : n.children) {
        if (c && holds_noexcept_expr(*c)) return true;
    }
    return false;
}

// Every function-like node with a still-undecided condition, with the
// scope its condition is looked up from (post-scope only).
void collect_undecided_specs(Node& n, SymbolTable* st, const Scope* scope,
                             std::vector<std::pair<Node*, const Scope*>>& out) {
    // An operand of `noexcept(e)` is replaced wholesale by its BoolLit;
    // nothing under it may be held across the fold.
    if (n.kind == NodeKind::NoexceptExpr) return;
    if (st) {
        if (const Scope* s = st->scope_for(&n)) scope = s;
    }
    if (Node* spec = exception_spec_child(n)) {
        if (spec->keyword_id == KeywordId::Invalid) out.push_back({&n, scope});
    }
    for (auto& c : n.children) {
        if (c) collect_undecided_specs(*c, st, scope, out);
    }
}

std::optional<bool> literal_truth(const Node& folded) {
    if (folded.kind == NodeKind::BoolLit) return folded.keyword_id == KeywordId::True;
    if (folded.kind == NodeKind::IntegerLit) return folded.int_value != 0;
    return std::nullopt;
}

// One decision round: a condition that holds no `noexcept(e)` any more
// and evaluates is stamped. True when any was. Before scopes exist
// (`st` null) only a constant expression on its own decides; nothing
// that names an entity can fold there.
bool decide_specs(const std::vector<std::pair<Node*, const Scope*>>& specs,
                  const target::TargetInfo& ti, SymbolTable* st) {
    bool changed = false;
    for (const auto& [fn, scope] : specs) {
        Node* spec = exception_spec_child(*fn);
        if (!spec || spec->keyword_id != KeywordId::Invalid) continue;
        if (spec->children.empty() || !spec->children[0]) continue;
        const Node& cond = *spec->children[0];
        if (holds_noexcept_expr(cond)) continue;
        std::optional<bool> v;
        if (st) {
            v = evaluate_exception_condition(cond, *st, scope);
        } else if (NodePtr folded = try_fold_constant(cond, ti)) {
            v = literal_truth(*folded);
        }
        if (!v) continue;
        stamp_spec(*fn, *v);
        changed = true;
    }
    return changed;
}

// The shared driver of both passes: alternate "decide the conditions
// that evaluate" and "fold the noexcept operators whose operands are
// decided" until neither moves (`noexcept(noexcept(g()))` waits on g's
// own condition). `settle` (pass 2) then folds what is left.
void run_noexcept_folds(Node& root, const target::TargetInfo& ti,
                        SymbolTable* st, bool settle) {
    const ALaterFoldAnswers later(settle);
    std::vector<std::pair<Node*, const Scope*>> specs;
    collect_undecided_specs(root, st, st ? &st->root() : nullptr, specs);
    // Bounded: a round that decides no condition and folds no operator
    // ends the loop; the cap only guards a pathological chain.
    for (int round = 0; round < 64; ++round) {
        bool changed = decide_specs(specs, ti, st);
        const NoexceptIndex index(root, st);
        if (fold_noexcept_operator_rec(root, index, st, st ? &st->root() : nullptr, false,
                                       nullptr)) {
            changed = true;
        }
        if (!changed) break;
    }
    if (!settle) return;
    const NoexceptIndex index(root, st);
    fold_noexcept_operator_rec(root, index, st, st ? &st->root() : nullptr, true, nullptr);
    // A condition that waited on one of those operators.
    decide_specs(specs, ti, st);
    // A function TYPE whose condition is still open (it names a template
    // parameter, or nothing here can evaluate it) reads as
    // potentially-throwing, the reading it always had: its identity is
    // the flag alone, and a leftover child would split structurally
    // equal types (`types_equal`, the canonical speller).
    for (const auto& [fn, scope] : specs) {
        (void)scope;
        Node* spec = fn->kind == NodeKind::FunctionType ? exception_spec_child(*fn) : nullptr;
        if (!spec) continue;
        // #2943 — one that names a template parameter
        // (`void (*tp)() noexcept(sizeof(T) < 8)`) is each
        // specialisation's: the instance decides its copy.
        if (st && !spec->children.empty() && spec->children[0]
            && tree_has_dependent_name_ref(*spec->children[0])) continue;
        stamp_spec(*fn, false);
    }
}

// Mirror every decided condition into the Declarations scope_builder
// filed before it was decided — the flag type identity, the [conv.fctptr]
// ranks and the implicit-member nothrow probes read.
// A declaration whose node the tree walk did not reach (a lambda's
// synthesized call operator lives outside the tree) is decided here, in
// its own scope.
void stamp_declarations(SymbolTable& st, const Scope& scope,
                        std::unordered_set<const Scope*>& seen) {
    if (!seen.insert(&scope).second) return;
    for (const auto& [name, decls] : scope.by_name) {
        (void)name;
        for (Declaration* d : decls) {
            if (!d || !d->ast_node) continue;
            Node& fn = const_cast<Node&>(*d->ast_node);
            Node* spec = exception_spec_child(fn);
            if (!spec) continue;
            if (spec->keyword_id == KeywordId::Invalid && !spec->children.empty()
                && spec->children[0]) {
                const Scope* where = st.scope_for(&fn);
                if (!where) where = d->owning_scope;
                if (const auto v = evaluate_exception_condition(*spec->children[0], st, where)) {
                    stamp_spec(fn, *v);
                }
            }
            if (spec->keyword_id == KeywordId::True) d->is_noexcept = true;
            else if (spec->keyword_id == KeywordId::False) d->is_noexcept = false;
        }
    }
    for (const Scope* c : scope.children) {
        if (c) stamp_declarations(st, *c, seen);
    }
}

}  // namespace

// The expression `c` of `explicit(c)` in `mods`; `declared`: what the list is before.
static NodePtr* explicit_condition(Node& mods, const Node*& declared) {
    NodePtr* found = nullptr;
    for (Node* list = &mods; list && list->kind == NodeKind::DeclModifierList && !list->children.empty();
         declared = list = list->children.back().get()) {
        for (std::size_t k = 0; k + 2 < list->children.size(); ++k) {
            const Node* const word = list->children[k].get();
            Node* const group = list->children[k + 1].get();
            if (word && word->kind == NodeKind::TokenKw && word->keyword_id == KeywordId::Explicit && group
                && (group->kind == NodeKind::ParenExpr || group->kind == NodeKind::ParenGroup)
                && group->children.size() == 1 && group->children[0]) found = &group->children[0];
        }
    }
    return found;
}

static bool decide_explicit_conditions(Node& n, SymbolTable& st, Scope* cls) {
    bool waits = false;
    if (n.kind == NodeKind::ClassDecl) {
        cls = st.scope_for(&n);
        if (cls && cls->kind != ScopeKind::Class) cls = nullptr;
    }
    if (n.kind == NodeKind::DeclModifierList && cls) {
        const Node* declared = nullptr;
        NodePtr* const condition = explicit_condition(n, declared);
        if (condition && (*condition)->kind != NodeKind::BoolLit) {
            if (const auto v = evaluate_instance_exception_condition(**condition, st, cls, /*settle=*/true,
                                                                     /*waits=*/true)) {
                auto value = std::make_unique<Node>();
                value->kind = NodeKind::BoolLit;
                value->keyword_id = *v ? KeywordId::True : KeywordId::False;
                value->start_loc = (*condition)->start_loc;
                value->end_loc = (*condition)->end_loc;
                value->tu_index = (*condition)->tu_index;
                *condition = std::move(value);
                for (const auto& [name, decls] : cls->by_name) {
                    (void)name;
                    for (Declaration* const d : decls)
                        if (d && d->ast_node == declared) d->is_explicit = *v;
                }
            } else {
                waits = !tree_has_dependent_name_ref(**condition);
            }
        }
    }
    for (const auto& c : n.children)
        if (c && decide_explicit_conditions(*c, st, cls)) waits = true;
    return waits;
}

// Contract in fold_constants.h.
bool decide_explicit_conditions(Node& tree, SymbolTable& st) { return decide_explicit_conditions(tree, st, nullptr); }

const Node* exception_spec_of(const Node& fn) {
    return exception_spec_child(const_cast<Node&>(fn));
}

// `sizeof(u)` with `template <class T> int f(T u)`: no name in it is dependent.
static bool names_parameter_of_dependent_type(const Node& n) {
    const Declaration* const d = n.kind == NodeKind::NameRef ? n.resolved_decl : nullptr;
    const Node* const p = d && d->kind == DeclKind::Variable ? d->ast_node.get() : nullptr;
    if (p && !d->synthesized_type && p->kind == NodeKind::ParamDecl && !p->children.empty() && p->children[0]
        && tree_has_dependent_name_ref(*p->children[0])) return true;
    return std::any_of(n.children.begin(), n.children.end(), [](const NodePtr& c) {
        return c && names_parameter_of_dependent_type(*c);
    });
}

// The variables of the tree around an expression, by name. In an instance a name still means the
// variable of the template, whose type is `T`.
using DeclaredTypes = std::vector<std::pair<std::string_view, const Node*>>;
static NodePtr type_of_object(const Node& object, SymbolTable& st, const Scope* scope, const DeclaredTypes& declared) {
    const Node* known = nullptr;
    if (object.kind == NodeKind::NameRef)
        for (const auto& [name, declaration] : declared)
            if (name == object.text) known = declaration;
    return known && !(object.resolved_decl && object.resolved_decl->ast_node == known)
        ? deep_copy(*known->children[0]) : infer_unevaluated_type(object, st, scope);
}

// The class that `type` names; an instance is made where that is possible now.
static const Declaration* class_made_for_type(const Node& type, SymbolTable& st, const Scope* scope) {
    const Declaration* const cls = class_instance_for_type(type, st, scope, st.instance_registry());
    if ((cls && !cls->is_template) || type.kind != NodeKind::TemplateId) return cls;
    if (class_instance_for_layout(type, st)) return class_instance_for_type(type, st, scope, st.instance_registry());
    if (!tree_has_dependent_name_ref(type)) st.constants_wait_for_classes = true;
    return cls;
}

// The condition with the calls of objects written out, as `S{}.operator()()` for `S{}()`, and with the
// instance `S<int>` for the class of an object `S<int>{}`: what `eval` reads. `written` is set when
// there was one.
static NodePtr with_member_calls(const Node& condition, SymbolTable& st, const Scope* scope,
                                 const DeclaredTypes& declared = {}, bool* written = nullptr) {
    const auto class_of = [&](const Node& type) {
        const Declaration* const cls = class_made_for_type(type, st, scope);
        return cls && cls->kind == DeclKind::Type && !cls->is_template && !cls->template_decl_node && cls->ast_node
            && cls->ast_node->kind == NodeKind::ClassDecl ? cls : nullptr;
    };
    NodePtr out = deep_copy(condition);
    const std::function<void(Node&)> visit = [&](Node& n) {
        for (const auto& c : n.children) if (c) visit(*c);
        if (n.kind != NodeKind::CallExpr || n.children.size() != 2 || !n.children[0] || !n.children[1]) return;
        Node& callee = *n.children[0];
        if (callee.kind == NodeKind::TemplateId && !callee.children.empty() && callee.children[0]
            && callee.children[0]->resolved_decl && callee.children[0]->resolved_decl->kind == DeclKind::Type) {
            const Declaration* const cls = class_of(callee);
            if (!cls) return;
            callee.kind = NodeKind::NameRef;
            callee.children.clear();
            callee.text = cls->name;
            callee.resolved_decl = const_cast<Declaration*>(cls);
            if (written) *written = true;
            return;
        }
        if (callee.kind == NodeKind::MemberAccess && callee.children.size() == 2 && callee.children[0] && callee.children[1]) {
            const Node& of = *ast_helpers::peel_parens(callee.children[0].get());
            const Declaration* const cls = of.kind == NodeKind::CallExpr && !of.children.empty() && of.children[0]
                ? of.children[0]->resolved_decl : nullptr;
            // The pattern's member: `eval` finds the one of the instance.
            if (cls && cls->kind == DeclKind::Type && cls->is_specialization)
                callee.children[1]->resolved_decl = n.resolved_decl = nullptr;
            if (callee.punct_id == PunctuatorId::Arrow || callee.children[1]->kind != NodeKind::NameRef) return;
            const Declaration* const member = callee.children[1]->resolved_decl;
            if (member && !(member->owning_scope && member->owning_scope->owning_decl
                            && member->owning_scope->owning_decl->template_decl_node)) return;
            const NodePtr type = type_of_object(of, st, scope, declared);
            const Node* core = type.get();
            while (core && !core->children.empty()
                   && (core->kind == NodeKind::ReferenceType || core->kind == NodeKind::QualifiedType)) core = core->children[0].get();
            const Declaration* const made = core ? class_of(*core) : nullptr;
            const auto* const named = made && made->introduced_scope
                ? made->introduced_scope->find_direct(callee.children[1]->text) : nullptr;
            if (named && named->size() == 1 && named->front()->kind == DeclKind::Function && !named->front()->is_template) {
                callee.children[1]->resolved_decl = n.resolved_decl = named->front();
                if (written) *written = true;
            }
            return;
        }
        const Node& object = *ast_helpers::peel_parens(&callee);
        const Declaration* const d = object.resolved_decl;
        if (n.children[1]->kind != NodeKind::ArgList
            || !(object.kind == NodeKind::CallExpr
                 || (object.kind == NodeKind::NameRef && (!d || d->kind == DeclKind::Variable)))) return;
        const NodePtr type = type_of_object(object, st, scope, declared);
        const Node* const core = type ? ast_helpers::peel_cv(type.get()) : nullptr;
        const Declaration* const cls = core && (core->kind == NodeKind::NameRef || core->kind == NodeKind::TemplateId)
            ? class_of(*core) : nullptr;
        const auto* const operators = cls && cls->introduced_scope ? cls->introduced_scope->find_direct("operator()") : nullptr;
        if (!operators || operators->size() != 1 || operators->front()->is_template) return;
        auto name = std::make_unique<Node>(), member = std::make_unique<Node>();
        name->kind = NodeKind::NameRef;
        name->text = operators->front()->name;
        name->resolved_decl = n.resolved_decl = operators->front();
        member->kind = NodeKind::MemberAccess;
        member->punct_id = PunctuatorId::Dot;
        member->children.push_back(deep_copy(object));
        member->children.push_back(std::move(name));
        n.children[0] = std::move(member);
        if (written) *written = true;
    };
    visit(*out);
    return out;
}

static NodePtr call_of_conversion(const Node& object, const Node& wanted, bool allow_explicit, SymbolTable& st,
                                  const Scope* scope, const DeclaredTypes& declared = {});   // below

// A condition that is an object of a class is contextually converted to `bool` ([except.spec]/2,
// [conv.general]/4): the call of the conversion function in `noexcept(S{})`, `noexcept(bool(S{}))`.
// Null when the condition is none, or when the function is not known.
static NodePtr with_called_conversion(const Node& condition, SymbolTable& st, const Scope* scope) {
    const Node& whole = *ast_helpers::peel_parens(&condition);
    const bool negation = whole.kind == NodeKind::UnaryOp && whole.punct_id == PunctuatorId::LogicalNot;
    if (negation || (whole.kind == NodeKind::BinaryOp && (whole.punct_id == PunctuatorId::LogicalAnd
                                                          || whole.punct_id == PunctuatorId::LogicalOr))) {
        // The built-in operator converts its operands so ([expr.unary.op]/9, [expr.log.and], [expr.log.or]).
        std::vector<const Node*> operands;
        for (const auto& c : whole.children) operands.push_back(c.get());
        const OperatorCandidates declared = operator_candidates(st, operands, scope, negation ? "operator!"
            : whole.punct_id == PunctuatorId::LogicalAnd ? "operator&&" : "operator||", st.instance_registry());
        if (!declared.complete || declared.any_viable) return nullptr;
        NodePtr out = deep_copy(whole);
        bool converted = false;
        for (NodePtr& c : out->children) {
            NodePtr read = with_called_conversion(*c, st, scope);
            if (!read) continue;
            c = std::move(read);
            converted = true;
        }
        return converted ? std::move(out) : nullptr;
    }
    const auto is_bool = [](const Node* t) {
        return t && t->kind == NodeKind::BuiltinType && t->keyword_id == KeywordId::Bool; };
    const Node* object = ast_helpers::peel_parens(&condition);
    while (object->children.size() == 2 && is_bool(object->children[0].get()) && object->children[1]) {
        const Node& operand = *object->children[1];
        const bool cast = object->kind == NodeKind::CastExpr
            || (object->kind == NodeKind::NamedCast && object->keyword_id == KeywordId::StaticCast);
        const bool call = object->kind == NodeKind::CallExpr && operand.children.size() == 1 && operand.children[0]
            && (operand.kind == NodeKind::ArgList || operand.kind == NodeKind::InitList);
        if (!cast && !call) break;
        object = ast_helpers::peel_parens(cast ? &operand : operand.children[0].get());
    }
    Node wanted;
    wanted.kind = NodeKind::BuiltinType;
    wanted.keyword_id = KeywordId::Bool;
    return call_of_conversion(*object, wanted, /*allow_explicit=*/true, st, scope);
}

// The call of the conversion function that makes a value of the builtin type `wanted` of `object`,
// an expression of class type. Null when it is none, or when the function is not known.
static NodePtr call_of_conversion(const Node& object, const Node& wanted, bool allow_explicit, SymbolTable& st,
                                  const Scope* scope, const DeclaredTypes& declared) {
    const NodePtr type = type_of_object(object, st, scope, declared);
    const Node* core = type.get();
    bool is_const = false, lvalue = false;
    for (; core && !core->children.empty()
           && (core->kind == NodeKind::ReferenceType || core->kind == NodeKind::QualifiedType);
         core = core->children[0].get()) {
        if (core->kind == NodeKind::ReferenceType) lvalue = core->punct_id == PunctuatorId::Amp;
        else is_const |= core->keyword_id == KeywordId::Const;
    }
    if (!core || (core->kind != NodeKind::NameRef && core->kind != NodeKind::QualifiedName
                  && core->kind != NodeKind::TemplateId)) return nullptr;
    const Declaration* const cls = class_made_for_type(*core, st, scope);
    if (!cls || cls->kind != DeclKind::Type || cls->is_template || !cls->ast_node
        || cls->ast_node->kind != NodeKind::ClassDecl) return nullptr;
    lvalue = lvalue || object.kind == NodeKind::NameRef || object.kind == NodeKind::QualifiedName;
    const Declaration* selected = nullptr;
    bool undecided = false;
    if (!user_conversion_exists(*core, cls, wanted, nullptr, st, scope, lvalue, is_const, /*to_lvalue_ref=*/false,
                                allow_explicit, &selected, false, nullptr, nullptr, nullptr, &undecided)
        || undecided || !selected || selected->kind != DeclKind::Function || selected->is_template
        || !selected->ast_node || selected->ast_node->kind != NodeKind::FuncDef
        || selected->ast_node->children.empty() || !selected->ast_node->children[0]) return nullptr;
    const Node* const result = nttp_param_builtin(*selected->ast_node->children[0]);
    const auto kind = result ? int_kind_of(*result) : std::nullopt;
    if (!kind || (wanted.keyword_id == KeywordId::Bool && *kind != IntKind::Bool)) return nullptr;
    const auto make = [&](NodeKind kind) {
        auto n = std::make_unique<Node>();
        n->kind = kind;
        n->start_loc = object.start_loc;
        n->end_loc = object.end_loc;
        n->tu_index = object.tu_index;
        return n;
    };
    NodePtr member = make(NodeKind::MemberAccess), name = make(NodeKind::NameRef), call = make(NodeKind::CallExpr);
    member->punct_id = PunctuatorId::Dot;
    name->text = selected->name;
    name->resolved_decl = call->resolved_decl = const_cast<Declaration*>(selected);
    member->children.push_back(deep_copy(object));
    member->children.push_back(std::move(name));
    call->children.push_back(std::move(member));
    call->children.push_back(make(NodeKind::ArgList));
    return call;
}

std::optional<bool> evaluate_exception_condition(const Node& condition,
                                                 SymbolTable& st,
                                                 const Scope* scope, bool* trait_waits) {
    if (holds_noexcept_expr(condition) || tree_has_dependent_name_ref(condition) || holds_class_pattern(condition)
        || names_parameter_of_dependent_type(condition)) {
        return std::nullopt;
    }
    if (NodePtr folded = try_fold_constant(condition, st.target_info())) {
        if (const auto v = literal_truth(*folded)) return v;
    }
    if (NodePtr read = with_member_calls(condition, st, scope)) {
        if (NodePtr converted = with_called_conversion(*read, st, scope)) read = std::move(converted);
        const NodePtr folded = try_fold_constant(*read, st, scope);
        if (const auto v = folded ? literal_truth(*folded) : std::nullopt) return v;
    }
    const semantics::AskingForACondition asks(condition);
    const ConstraintResult r = evaluate_constraint(condition, {}, {}, st, scope);
    if (r.undecided) return condition_with_all_templates(condition, st, scope, trait_waits);
    return r.satisfied;
}

std::optional<bool> evaluate_instance_exception_condition(const Node& condition,
                                                          SymbolTable& st,
                                                          const Scope* scope, bool settle, bool waits) {
    const ALaterFoldAnswers later(g_a_later_fold_answers || waits);
    if (!holds_noexcept_expr(condition) || tree_has_dependent_name_ref(condition)) {
        return evaluate_exception_condition(condition, st, scope);
    }
    const Node* root = st.tu_root();
    if (!root) return std::nullopt;
    // Bounded: an operand that calls a function whose own condition
    // asks this one again nests.
    static int depth = 0;
    if (depth >= 8) return std::nullopt;
    struct Nest {
        Nest() { ++depth; }
        ~Nest() { --depth; }
    } nest;
    auto holder = std::make_unique<Node>();
    holder->children.push_back(deep_copy(condition));
    // Within one question about a specialization the program does not change,
    // and a pass with a window open says when the declarations of its root do.
    static thread_local std::shared_ptr<const NoexceptIndex> kept;
    static thread_local unsigned long kept_question = 0;
    static thread_local std::size_t kept_instances = 0;
    static thread_local DeclarationsState kept_state;
    const unsigned long question = DecltypeAnswersKept::question();
    const std::size_t instances = st.instance_registry() ? st.instance_registry()->entries().size() : 0;
    const DeclarationsState state = declarations_state(st);
    std::shared_ptr<const NoexceptIndex> index = kept;
    const bool in_question = question != 0 && question == kept_question && instances == kept_instances;
    const bool in_window = state.window != 0 && state == kept_state;
    if (!index || (!in_question && !in_window)) {
        index = std::make_shared<const NoexceptIndex>(*root, &st, state.window != 0);
        kept = question || state.window ? index : nullptr;
        kept_question = question;
        kept_instances = instances;
        kept_state = state;
    } else if (fold_maps_checked() && !index->same_as(NoexceptIndex(*root, &st))) {
        std::fprintf(stderr, "cpplet: CPPLET_DBG_FOLD_MAPS: the kept index of exception specifications is stale\n");
        std::abort();
    }
    fold_noexcept_operator_rec(*holder, *index, &st, scope, settle, nullptr);
    return evaluate_exception_condition(*holder->children[0], st, scope);
}

bool new_or_delete_may_throw(const Node& expr, SymbolTable& st, const Scope* scope) {
    return (expr.kind == NodeKind::NewExpr && new_may_throw(expr, &st, scope, true) == Throws::Yes)
        || (expr.kind == NodeKind::DeleteExpr && delete_may_throw(expr, &st, scope, true) == Throws::Yes);
}

bool new_or_delete_waits(const Node& expr, SymbolTable& st, const Scope* scope) {
    const ALaterFoldAnswers later(true);
    return (expr.kind == NodeKind::NewExpr && new_may_throw(expr, &st, scope, true) == Throws::Later)
        || (expr.kind == NodeKind::DeleteExpr && delete_may_throw(expr, &st, scope, true) == Throws::Later)
        || std::any_of(expr.children.begin(), expr.children.end(), [&](const NodePtr& c) {
               return c && c->kind != NodeKind::LambdaExpr && new_or_delete_waits(*c, st, scope); });
}

bool value_initialization_known_throwing(const Node& operand, SymbolTable& st) {
    const Node* p = &operand;
    while (p->kind == NodeKind::ParenExpr && p->children.size() == 1 && p->children[0]) {
        p = p->children[0].get();
    }
    if (p->kind != NodeKind::CallExpr || p->children.size() != 2 || !p->children[0]
        || !p->children[1]
        || (p->children[1]->kind != NodeKind::ArgList
            && p->children[1]->kind != NodeKind::InitList)
        || !p->children[1]->children.empty()) {
        return false;
    }
    // A NON-template class named directly: a specialisation's
    // constructor may read its arguments, and an alias is not followed.
    const Node* callee = p->children[0].get();
    const Declaration* d = nullptr;
    if (callee->kind == NodeKind::NameRef) {
        d = callee->resolved_decl;
    } else if (callee->kind == NodeKind::QualifiedName && !callee->children.empty()) {
        for (const auto& c : callee->children) {
            if (!c || c->kind != NodeKind::NameRef) return false;
        }
        d = callee->resolved_decl ? callee->resolved_decl
                                  : callee->children.back()->resolved_decl;
    }
    const Node* cls = d && d->kind == DeclKind::Type ? d->ast_node.get() : nullptr;
    if (!cls || cls->kind != NodeKind::ClassDecl) return false;
    const Node* body = nullptr;
    for (const auto& c : cls->children) {
        if (c && c->kind == NodeKind::ClassBody) body = c.get();
    }
    if (!body) return false;
    // The constructors declared in the class that admit no argument. A
    // template one loses to a non-template one ([over.match.best.general]
    // /2.4) and is never the trusted verdict; two non-template ones are
    // ambiguous; none means an implicit or a template constructor.
    const Node* chosen = nullptr;
    for (const auto& m : body->children) {
        const Node* f = m.get();
        if (f && f->kind == NodeKind::DeclModifierList && !f->children.empty()) {
            f = f->children.back().get();
        }
        if (!f || (f->kind != NodeKind::CtorDecl && f->kind != NodeKind::CtorDef)) continue;
        if (!arity_admits(*f, 0)) continue;
        if (chosen) return false;
        chosen = f;
    }
    // User-provided: not defaulted or deleted on its first declaration
    // ([dcl.fct.def.default]/5). Only then is the specification the
    // written one alone, independent of members, bases and their
    // initialisers.
    if (!chosen || chosen->is_defaulted || chosen->is_deleted) return false;
    switch (spec_state(*chosen)) {
        case SpecState::Throwing: return true;
        case SpecState::Nothrow: return false;
        case SpecState::Undecided: break;
    }
    Node* spec = exception_spec_child(const_cast<Node&>(*chosen));
    if (!spec || spec->children.empty() || !spec->children[0]
        || tree_has_dependent_name_ref(*spec->children[0])) {
        return false;
    }
    const Scope* where = st.scope_for(chosen);
    const std::optional<bool> v = evaluate_exception_condition(*spec->children[0], st,
                                                               where ? where : &st.root());
    return v && !*v;
}

void fold_noexcept_operator(Node& root, const target::TargetInfo& ti) {
    run_noexcept_folds(root, ti, nullptr, false);
}

namespace {

// An operator the pattern left for its instances: one outside every
// template the instance tree still holds (a member template's own
// dependent operators wait for ITS instances).
bool holds_instance_noexcept_expr(const Node& n) {
    if (n.kind == NodeKind::NoexceptExpr) return true;
    if (n.kind == NodeKind::TemplateDecl) return false;
    // A function type whose condition named a parameter of the pattern.
    if (n.kind == NodeKind::FunctionType && exception_spec_of(n)) return true;
    for (const auto& c : n.children) {
        if (c && holds_instance_noexcept_expr(*c)) return true;
    }
    return false;
}

// Fold what `tree` still holds outside every template, with the
// conditions that waited on it (`noexcept(noexcept(T()))`); any other
// undecided condition of an instance is `function_is_nothrow`'s.
void fold_pending_noexcept(Node& tree, const NoexceptIndex& index, SymbolTable& st,
                           const Scope* scope) {
    const target::TargetInfo& ti = st.target_info();
    std::vector<std::pair<Node*, const Scope*>> specs;
    collect_undecided_specs(tree, &st, scope, specs);
    specs.erase(std::remove_if(specs.begin(), specs.end(),
                               [](const std::pair<Node*, const Scope*>& e) {
        const Node* spec = exception_spec_of(*e.first);
        return !spec || spec->children.empty() || !spec->children[0]
            || (e.first->kind != NodeKind::FunctionType
                && !holds_noexcept_expr(*spec->children[0]));
    }), specs.end());
    for (int round = 0; round < 64; ++round) {
        bool changed = decide_specs(specs, ti, &st);
        if (fold_noexcept_operator_rec(tree, index, &st, scope, false, nullptr)) {
            changed = true;
        }
        if (!changed) break;
    }
    fold_noexcept_operator_rec(tree, index, &st, scope, true, nullptr);
    decide_specs(specs, ti, &st);
    // A function type still open reads as potentially-throwing, as in
    // pass 2 (its identity is the flag alone).
    for (const auto& [fn, unused] : specs) {
        (void)unused;
        if (fn->kind == NodeKind::FunctionType && exception_spec_child(*fn)) {
            stamp_spec(*fn, false);
        }
    }
}

}  // namespace

void fold_noexcept_operator_in_instances(InstanceRegistry& registry, SymbolTable& st,
                                         std::size_t from, Node* tu_root) {
    const Node* root = st.tu_root();
    if (!root) return;
    std::optional<NoexceptIndex> index;
    // The instances are written, the declarations of the root are not: a function whose own condition
    // is asked for on the way needs the same index.
    std::optional<FoldMapWindow> fold_maps;
    for (std::size_t i = from; i < registry.entries().size(); ++i) {
        const auto& inst = registry.entries()[i];
        if (!inst || inst->pruned || !inst->tree) continue;
        Node& tree = *inst->tree;
        if (!holds_instance_noexcept_expr(tree)) continue;
        if (!fold_maps) fold_maps.emplace(st, "fold_noexcept_operator_in_instances");
        if (!index) index.emplace(*root, &st);
        // Null scope, as `evaluate_if_constexpr_in_registry_tail` reads
        // an instance: nothing inside a substituted copy is bound.
        fold_pending_noexcept(tree, *index, st, nullptr);
    }
    fold_maps.reset();
    // The translation unit's own tree: a static member's initializer
    // that `fold_intrinsics` inlined from a specialisation
    // (`S<Thr>::v` with `v = noexcept(T())`) arrives substituted. After the
    // instances: `noexcept(w.f())` is what the member of `W<int>` says.
    if (tu_root && holds_instance_noexcept_expr(*tu_root)) {
        if (!index) index.emplace(*root, &st);
        fold_pending_noexcept(*tu_root, *index, st, &st.root());
    }
}

namespace {

// #2944 — a qualified name whose qualifier a substitution made a
// fundamental type (`T::value` with T = int): never well-formed — except
// inside a requires-expression, where it only makes the requirement false.
// A placeholder is no fundamental type: deduction from the parameter of a
// generic lambda binds `T` to its `auto`, which is no specialisation.
bool fundamental_keyword(KeywordId kw) {
    switch (kw) {
    case KeywordId::Void: case KeywordId::Bool: case KeywordId::Char:
    case KeywordId::Char8T: case KeywordId::Char16T: case KeywordId::Char32T:
    case KeywordId::WCharT: case KeywordId::Short: case KeywordId::Int:
    case KeywordId::Long: case KeywordId::Float: case KeywordId::Double:
    case KeywordId::Signed: case KeywordId::Unsigned: case KeywordId::Int128:
        return true;
    default:
        return false;
    }
}

const Node* builtin_qualifier(const Node& n) {
    if (n.kind == NodeKind::RequiresExpr) return nullptr;
    if (n.kind == NodeKind::QualifiedName && !n.children.empty() && n.children[0]
        && n.children[0]->kind == NodeKind::BuiltinType
        && fundamental_keyword(n.children[0]->keyword_id)) return &n;
    for (const auto& c : n.children) {
        if (!c) continue;
        if (const Node* q = builtin_qualifier(*c)) return q;
    }
    return nullptr;
}

std::string builtin_spelling(KeywordId kw, std::uint8_t mods);

void check_selected_specs(const Node& n, const NoexceptIndex& index, SymbolTable& st,
                          const Scope* scope, Diagnostics& diag,
                          std::set<std::pair<const Node*, std::string>>& reported) {
    // A lambda's body is checked in its closure class's `operator()` —
    // and only there, because a generic lambda's operator() is a template
    // while the LambdaExpr still spells its parameter `auto`.
    if (n.kind == NodeKind::TemplateDecl || n.kind == NodeKind::RequiresExpr
        || n.kind == NodeKind::LambdaExpr) return;
    if (const Scope* s = st.scope_for(&n)) scope = s;
    if (n.kind == NodeKind::CallExpr && !n.children.empty() && n.children[0]) {
        const Node& callee = *n.children[0];
        const Node* head = callee.kind == NodeKind::TemplateId && !callee.children.empty()
            ? callee.children[0].get() : &callee;
        const auto* decls = head && head->kind == NodeKind::NameRef
            && !index.names_variable(head->text) ? index.lookup(head->text) : nullptr;
        // Only the ONE function of that name in the translation unit, a
        // function template the call's name is pinned to: then the call
        // selects its specialisation, and [except.spec]/13 needs (so
        // instantiates) its exception specification.
        const Declaration* pinned = head ? head->resolved_decl : nullptr;
        if (decls && decls->size() == 1 && pinned && pinned->kind == DeclKind::Function) {
            const IndexedDecl& d = decls->front();
            const Node* spec = exception_spec_of(*d.fn);
            if (d.template_decl && !d.class_params && spec
                && spec->keyword_id == KeywordId::Invalid
                && (pinned->ast_node == d.fn || pinned->ast_node == d.template_decl)) {
                bool ill_formed = false;
                const NodePtr cond = substituted_condition(d, n, scope, st, &ill_formed);
                if (cond && ill_formed) {
                    if (const Node* q = builtin_qualifier(*cond)) {
                        const Node& type = *q->children[0];
                        std::string spelled = builtin_spelling(type.keyword_id, type.type_modifiers);
                        if (reported.insert({d.fn, spelled}).second) {
                            DiagnosticLocation at;
                            at.line = static_cast<std::uint32_t>(q->start_loc.line);
                            at.column = static_cast<std::uint32_t>(q->start_loc.column);
                            diag.error(at, "type '" + spelled
                                + "' cannot be used prior to '::' because it has no members");
                        }
                    }
                }
            }
        }
    }
    for (const auto& c : n.children) {
        if (c) check_selected_specs(*c, index, st, scope, diag, reported);
    }
}

}  // namespace

void validate_selected_exception_specs(const Node& root, Diagnostics& diag, SymbolTable& st) {
    const NoexceptIndex index(root, &st);
    std::set<std::pair<const Node*, std::string>> reported;
    check_selected_specs(root, index, st, &st.root(), diag, reported);
}

void validate_noexcept_conditions(const Node& n, Diagnostics& diag,
                                  const target::TargetInfo& ti) {
    // A template's condition is instantiated per specialisation
    // ([except.spec]/13); only a non-template's is judged here.
    if (n.kind == NodeKind::TemplateDecl || n.kind == NodeKind::RequiresExpr) return;
    if (is_function_like(n.kind)) {
        const Node* spec = exception_spec_of(n);
        if (spec && !spec->children.empty() && spec->children[0]
            && !holds_noexcept_expr(*spec->children[0])
            && !tree_has_dependent_name_ref(*spec->children[0])) {
            const NodePtr folded = try_fold_constant(*spec->children[0], ti);
            if (folded && folded->kind == NodeKind::IntegerLit
                && folded->int_value != 0 && folded->int_value != 1) {
                DiagnosticLocation at;
                at.line = static_cast<std::uint32_t>(spec->children[0]->start_loc.line);
                at.column = static_cast<std::uint32_t>(spec->children[0]->start_loc.column);
                diag.error(at,
                    "noexcept specifier argument evaluates to "
                    + std::to_string(folded->int_value)
                    + ", which cannot be narrowed to type 'bool'");
            }
        }
    }
    for (const auto& c : n.children) {
        if (c) validate_noexcept_conditions(*c, diag, ti);
    }
}

void stamp_exception_specs(Node& root, SymbolTable& st) {
    const FoldMapWindow fold_maps(st, "stamp_exception_specs");
    run_noexcept_folds(root, st.target_info(), &st, true);
    std::unordered_set<const Scope*> seen;
    stamp_declarations(st, st.root(), seen);
    decide_explicit_conditions(root, st);
}

// The template that `tid` names, by its declaration: a class, alias or variable template, or a member of a class template,
// `Num<1>::In<true>`, that nothing is pinned to before `Num<1>` is made. A specialization of the class around it may have
// another member of the name: none then.
const Node* template_named_by(const Node& tid) {
    const Node* const h = tid.children.empty() ? nullptr : tid.children[0].get();
    if (!h) return nullptr;
    const Node* const leaf = h->kind == NodeKind::QualifiedName && !h->children.empty() ? h->children.back().get() : h;
    const auto fixes_arguments = [](const Node* n) {
        return n && (n->kind == NodeKind::ClassDecl || n->kind == NodeKind::UsingAliasDecl || n->kind == NodeKind::VarDecl);
    };
    if (const Declaration* const d = h->resolved_decl ? h->resolved_decl : leaf ? leaf->resolved_decl : nullptr)
        return fixes_arguments(d->ast_node) ? d->template_decl_node.get() : nullptr;
    if (!leaf || leaf == h || leaf->kind != NodeKind::NameRef || h->children.size() < 2) return nullptr;
    const Node* const owner = h->children[h->children.size() - 2].get();
    if (!owner || owner->kind != NodeKind::TemplateId) return nullptr;
    const Node* const owner_head = owner->children[0]->kind == NodeKind::QualifiedName
        ? owner->children[0]->children.back().get() : owner->children[0].get();
    if (owner_head->resolved_decl && owner_head->resolved_decl->has_specialization) return nullptr;
    const Node* const around = template_named_by(*owner);
    const Node* const cls = around && around->children.size() == 2 ? around->children[1].get() : nullptr;
    if (!cls || cls->kind != NodeKind::ClassDecl) return nullptr;
    const Node* found = nullptr;
    for (const auto& body : cls->children) {
        if (!body || body->kind != NodeKind::ClassBody) continue;
        for (const auto& m : body->children) {
            const Node* const made = m && m->kind == NodeKind::TemplateDecl && m->children.size() == 2 ? m->children[1].get() : nullptr;
            const Node* const name = fixes_arguments(made) && !made->children.empty() ? made->children[0].get() : nullptr;
            if (name && name->kind == NodeKind::NameRef && name->text == leaf->text) found = m.get();
        }
    }
    return found;
}

namespace {
// #2204 — parameter-aware normalization is also needed before a trait
// specialization pick, not only before instance registration. An argument
// such as the constexpr name `v` in `K<v>` has the same fixed-type value
// as `K<65>`; the shared typed evaluator folds it without treating an
// object-identity parameter (`const int&`) as an integer value.
// #2058 (round 2, N1) — [temp.arg.nontype]/2 + [temp.type]/1.3: a
// non-type argument IS the value of the parameter's type it converts
// to, so `K<false>` and `K<0>` name ONE specialisation of `template<int
// N> struct K` — and must name one REGISTRY KEY, or each gets its own
// statics (`K<false>::c = 7; K<0>::c` read 0) and its own type. The
// key speller spells a literal as written (`false` vs `0`; a CharLit
// is already spelled by its value, #1228), so the boolean / integer
// mismatch is converted HERE, in the template-id itself, where every
// key path (the use-site speller and the instantiator's mapping) reads
// it: a BoolLit for a non-bool integral parameter becomes the
// IntegerLit 0 / 1 of that type, an IntegerLit 0 / 1 for a `bool`
// parameter the BoolLit. Only a class, alias or variable template pinned at
// the head (a function template's arguments select among overloads), only a parameter whose declared type is a builtin (cv / typedef /
// alias peeled — `nttp_param_builtin`), or an earlier type parameter
// bound to one; an `auto` parameter keeps `true` and `1` apart (they are
// different arguments there).
void normalize_fixed_nttp_args(const target::TargetInfo& ti, Node& tid) {
    if (tid.children.size() < 2 || !tid.children[0] || !tid.children[1]
        || tid.children[1]->kind != NodeKind::TemplateArgList) {
        return;
    }
    const Node* const named = template_named_by(tid);
    if (!named) return;
    const Node& td = *named;
    if (td.kind != NodeKind::TemplateDecl || td.children.empty()
        || !td.children[0]
        || td.children[0]->kind != NodeKind::TemplateParamList) {
        return;
    }
    const Node& params = *td.children[0];
    Node& args = *tid.children[1];
    if (params.children.empty()) return;
    for (std::size_t i = 0; i < args.children.size(); ++i) {
        // A trailing pack takes the arguments from its position on.
        const std::size_t at = std::min(i, params.children.size() - 1);
        const Node* p = params.children[at].get();
        if (!p || (i > at && !p->is_pack)) break;
        if (p->is_pack && at + 1 != params.children.size()) break;
        if (p->kind != NodeKind::TemplateNonTypeParam || p->children.empty()
            || !p->children[0] || !args.children[i]) {
            continue;
        }
        // `template<class T, T V>`: the type is what `T` is bound to.
        const std::size_t earlier = canonical::nttp_param_type_index(p, &params);
        const Node* const type = earlier < args.children.size() ? args.children[earlier].get()
                                                                : p->children[0].get();
        const Node* t = type ? nttp_param_builtin(*type) : nullptr;
        if (!t) continue;
        Node& a = *args.children[i];
        // #2605 — a floating parameter's argument is converted to its type
        // ([temp.arg.nontype]/1): `S<1.0>` IS `S<1.0L>` for `template<long
        // double D>`, and `S<vf>` is `S<0.5f>`'s value as written.
        if (is_floating_nttp_type(*type, ti)) {
            if (NodePtr f = fold_floating_constant_as(a, *type, ti))
                args.children[i] = std::move(f);
            continue;
        }
        // #2204 — a fixed-type argument has value identity even before
        // the general template-argument fold runs. Nested type arguments
        // such as K<v> must compare with K<65> during an earlier trait
        // specialization pick. Use the same parameter-typed evaluator as
        // instantiation; never fold a reference / auto argument this way.
        // Literal arguments retain the existing conversion rules below.
        if (!is_template_arg_literal(a)) {
            if (NodePtr folded = fold_nttp_argument_as_type(a, *type, ti)) {
                args.children[i] = std::move(folded);
                continue;
            }
        }
        if (t->keyword_id == KeywordId::Bool) {
            if (a.kind == NodeKind::IntegerLit && a.ud_suffix.empty()
                && (a.int_value == 0 || a.int_value == 1)) {
                auto b = std::make_unique<Node>();
                b->kind = NodeKind::BoolLit;
                b->keyword_id = a.int_value ? KeywordId::True
                                            : KeywordId::False;
                b->int_value = a.int_value;
                b->start_loc = a.start_loc;
                b->end_loc = a.end_loc;
                args.children[i] = std::move(b);
            }
            continue;
        }
        switch (t->keyword_id) {
            case KeywordId::Short:
            case KeywordId::Int:
            case KeywordId::Long:
                break;
            default:
                continue;   // character types / floating: not converted
        }
        if (a.kind != NodeKind::BoolLit) continue;
        const bool on = a.keyword_id == KeywordId::True || a.int_value != 0;
        NodePtr lit = make_int_lit(ti, on ? 1 : 0, a);
        stamp_literal_as_type(*lit, *type, ti);
        args.children[i] = std::move(lit);
    }
}
}  // namespace

void normalize_fixed_nttp_args_in(Node& n, const target::TargetInfo& ti) {
    if (n.kind == NodeKind::TemplateId) normalize_fixed_nttp_args(ti, n);
    for (auto& c : n.children) {
        if (c) normalize_fixed_nttp_args_in(*c, ti);
    }
}

namespace {
// The parameter the argument `index` of `tid` is for; null when not known.
const Node* parameter_of_argument(const Node& tid, std::size_t index) {
    const Node* head = tid.children.empty() ? nullptr : tid.children[0].get();
    const Declaration* d = head ? head->resolved_decl : nullptr;
    if (!d && head && head->kind == NodeKind::QualifiedName && !head->children.empty() && head->children.back())
        d = head->children.back()->resolved_decl;
    const Node* td = d ? d->template_decl_node.get() : nullptr;
    const Node* params = td && td->kind == NodeKind::TemplateDecl && !td->children.empty()
        ? td->children[0].get() : nullptr;
    if (!params || params->children.empty()) return nullptr;
    return params->children[std::min(index, params->children.size() - 1)].get();
}

// `owner` — the TemplateId whose argument list `n` is, when it is one:
// a REFERENCE parameter's slot is left as written (#2698).
// `keep_deduced` — so is the argument of `auto N`, whose type counts.
void fold_template_arg_constants_q(Node& n, const target::TargetInfo& ti,
                                   const SizeofQuery* q,
                                   const SelectedDefinitionQuery* calls = nullptr,
                                   const Node* owner = nullptr, bool keep_deduced = false,
                                   const SymbolTable* st = nullptr) {
    std::optional<ArgumentsWrittenIn> here;
    if (const Scope* const own = st ? st->scope_for(&n) : nullptr) here.emplace(own);
    if (n.kind == NodeKind::TemplateArgList) {
        for (std::size_t i = 0; i < n.children.size(); ++i) {
            Node& arg = *n.children[i];
            if (owner && template_arg_binds_object(*owner, i)) continue;
            if (keep_deduced && !is_template_arg_literal(arg)) {
                const Node* p = owner ? parameter_of_argument(*owner, i) : nullptr;
                if (!p) continue;
                // `S<true ? 2 : 1>` for `template <auto N> struct S`: the type is seen in the expression.
                if (p->kind == NodeKind::TemplateNonTypeParam && !p->children.empty() && p->children[0]
                    && type_contains_auto_anchor(*p->children[0])) {
                    const Node& bare = *ast_helpers::peel_parens(&arg);
                    if ((bare.kind != NodeKind::TernaryExpr && bare.kind != NodeKind::CommaExpr) || !nttp_literal_type(bare, ti)) continue;
                }
            }
            if (auto folded = fold_template_arg_q(arg, ti, q, calls)) {
                n.children[i] = std::move(folded);
            }
        }
    }
    // #2452 — a non-type parameter's DEFAULT that only the layout
    // authority can fold (`size_t Align = alignof(max_align_t)`, `N =
    // sizeof(P)` of a class) is folded where it is declared, so every
    // default filler (request, fold, partial-specialisation, the key
    // speller's `Defaults::Fill`) copies one literal. A default the builtin
    // folder already answers, or a dependent one, stays as written.
    if (q && n.kind == NodeKind::TemplateNonTypeParam && n.children.size() > 2
        && n.children[2] && !is_template_arg_literal(*n.children[2])
        && !try_fold_constant(*n.children[2], ti)) {
        if (auto folded = fold_template_arg_q(*n.children[2], ti, q, calls))
            n.children[2] = std::move(folded);
    }
    const Node* child_owner = n.kind == NodeKind::TemplateId ? &n : nullptr;
    for (auto& c : n.children) {
        if (c) fold_template_arg_constants_q(*c, ti, q, calls, child_owner, keep_deduced, st);
    }
    // #2058 N1 — AFTER the arguments are folded (post-order): `Raw<(bool)7>`
    // folds to `Raw<true>` above and is converted to `Raw<1>` here, in the
    // same pass, so no request ever sees the intermediate spelling (a
    // request filed between two passes would key a second instance).
    if (n.kind == NodeKind::TemplateId) normalize_fixed_nttp_args(ti, n);
}
}  // namespace

namespace {
void fold_concept_id_template_args(Node& n, SymbolTable& st);
}  // namespace

// Can the value of `n` come from an object of a class: a constant, a parameter, or `C{…}`?
static bool may_read_an_object(const Node& n) {
    switch (n.kind) {
    case NodeKind::NameRef:
    case NodeKind::QualifiedName: {
        const Declaration* d = n.resolved_decl;
        if (!d && n.kind == NodeKind::QualifiedName && !n.children.empty() && n.children.back())
            d = n.children.back()->resolved_decl;
        return !d || (d->kind == DeclKind::Variable && d->ast_node && !d->ast_node->children.empty()
                      && d->ast_node->children[0] && !nttp_param_builtin(*d->ast_node->children[0]));
    }
    case NodeKind::CallExpr:
        return n.children.size() == 2 && n.children[0] && n.children[1]
            && (!nttp_param_builtin(*n.children[0])
                || (n.children[1]->children.size() == 1 && n.children[1]->children[0]
                    && may_read_an_object(*n.children[1]->children[0])));
    case NodeKind::CastExpr:
        return n.children.size() == 2 && n.children[1] && may_read_an_object(*n.children[1]);
    case NodeKind::NamedCast:
        return n.keyword_id == KeywordId::StaticCast && n.children.size() == 2 && n.children[1]
            && may_read_an_object(*n.children[1]);
    case NodeKind::ParenExpr:
    case NodeKind::UnaryOp:
    case NodeKind::BinaryOp:
        return std::any_of(n.children.begin(), n.children.end(),
                           [](const NodePtr& c) { return c && may_read_an_object(*c); });
    default:
        return false;
    }
}

// The constant `n` with its objects of a class converted: `v` to the builtin type `wanted`, and in
// `v + 1` to the type of the other operand. Null when it has none, or one that is not understood.
static NodePtr with_converted_objects(const Node& n, const Node& wanted, SymbolTable& st, const Scope* scope,
                                      const DeclaredTypes& declared) {
    const auto call = [&](const Node& object, const Node& to, bool allow_explicit) {
        return call_of_conversion(object, to, allow_explicit, st, scope, declared);
    };
    const Node& e = *ast_helpers::peel_parens(&n);
    if (!may_read_an_object(e)) return nullptr;
    const bool cast = e.kind == NodeKind::CastExpr || e.kind == NodeKind::NamedCast;
    if (cast || (e.kind == NodeKind::CallExpr && nttp_param_builtin(*e.children[0]))) {
        const Node* const to = nttp_param_builtin(*e.children[0]);
        if (!to || !int_kind_of(*to)) return nullptr;
        const Node& operand = cast ? *e.children[1] : *e.children[1]->children[0];
        NodePtr read = call(*ast_helpers::peel_parens(&operand), *to, /*allow_explicit=*/true);
        if (!read) read = with_converted_objects(operand, *to, st, scope, declared);
        if (!read) return nullptr;
        NodePtr out = deep_copy(e);
        (cast ? out->children[1] : out->children[1]->children[0]) = std::move(read);
        return out;
    }
    if (e.kind != NodeKind::UnaryOp && e.kind != NodeKind::BinaryOp)
        return call(e, wanted, /*allow_explicit=*/false);
    std::string name(punct_spelling(e.punct_id));
    if (name.empty()) return nullptr;
    std::vector<const Node*> operands;
    for (const auto& c : e.children) operands.push_back(c.get());
    const OperatorCandidates functions = operator_candidates(st, operands, scope, "operator" + name, st.instance_registry());
    if (!functions.complete || functions.any_viable) return nullptr;
    NodePtr out;
    for (std::size_t i = 0; i < e.children.size(); ++i) {
        if (!e.children[i]) return nullptr;
        const NodePtr other = e.children.size() == 2 && e.children[1 - i]
            ? infer_unevaluated_type(*e.children[1 - i], st, scope) : nullptr;
        const Node* const to = other ? nttp_param_builtin(*other) : nullptr;
        NodePtr read = with_converted_objects(*e.children[i], to && int_kind_of(*to) ? *to : wanted, st, scope, declared);
        if (!read) continue;
        if (!out) out = deep_copy(e);
        out->children[i] = std::move(read);
    }
    return out;
}

// The builtin integral type that every template named by the head of `tid` gives its parameter `at`;
// null when there is none.
static const Node* integral_parameter_type(const Node& tid, std::size_t at, SymbolTable& st, const Scope* scope) {
    const Node* const head = tid.children[0].get();
    std::vector<const Declaration*> named;
    if (const Declaration* const d = head->resolved_decl ? head->resolved_decl
            : head->kind == NodeKind::QualifiedName && !head->children.empty() && head->children.back()
                ? head->children.back()->resolved_decl : nullptr) {
        named.push_back(d);
    }
    if (named.empty() || named.front()->kind == DeclKind::Function) {
        LookupRequest req;
        if (head->kind == NodeKind::NameRef) req.path = {head->text};
        for (const auto& c : head->children) {
            if (!c || head->kind != NodeKind::QualifiedName || c->kind != NodeKind::NameRef) return nullptr;
            req.path.push_back(c->text);
        }
        if (req.path.empty()) return nullptr;
        req.from_scope = const_cast<Scope*>(scope ? scope : &st.root());
        req.kind = LookupKind::Ordinary;
        req.tu = head->tu_index;
        apply_global_qualifier(st, *head, req);
        const LookupResult found = lookup(st, req);
        if (found.is_ambiguous) return nullptr;
        named.assign(found.candidates.begin(), found.candidates.end());
    }
    const Node* type = nullptr;
    for (const Declaration* const d : named) {
        const Node* const td = d ? d->template_decl_node.get() : nullptr;
        const Node* const params = td && td->kind == NodeKind::TemplateDecl && !td->children.empty()
            ? td->children[0].get() : nullptr;
        if (!params || params->kind != NodeKind::TemplateParamList || params->children.empty()) continue;
        const std::size_t last = params->children.size() - 1;
        const Node* const p = params->children[std::min(at, last)].get();
        if (!p || (at > last && !p->is_pack) || p->kind != NodeKind::TemplateNonTypeParam || p->children.empty()
            || !p->children[0]) continue;
        const std::size_t earlier = canonical::nttp_param_type_index(p, params);
        const NodePtr& bound = tid.children[1]->children[std::min(earlier, tid.children[1]->children.size() - 1)];
        const Node* const own = nttp_param_builtin(earlier < tid.children[1]->children.size() && bound ? *bound
                                                                                                       : *p->children[0]);
        if (!own || !int_kind_of(*own) || (type && int_kind_of(*type) != int_kind_of(*own))) return nullptr;
        type = own;
    }
    return type;
}

// In an instance a name has the mark of the template's variable, whose type depends on `T`.
static void unmark_names_of_the_template(Node& e, const DeclaredTypes& declared) {
    if (e.kind == NodeKind::NameRef && e.is_dependent && e.resolved_decl
        && e.resolved_decl->kind == DeclKind::Variable) {
        const Node* here = nullptr;
        for (const auto& [name, declaration] : declared)
            if (name == e.text) here = declaration;
        if (e.resolved_decl->ast_node != here && !(here && tree_has_dependent_name_ref(*here->children[0])))
            e.is_dependent = false;
    }
    for (const auto& c : e.children) if (c) unmark_names_of_the_template(*c, declared);
}

// An object of a class where an integral constant is wanted, `C<v>` and `int a[v]`, is converted to one
// by its conversion function ([expr.const]/10): `C<v>` is `C<4>`.
static void convert_objects_to_constants(Node& n, SymbolTable& st, const Scope* scope, bool constant,
                                         DeclaredTypes& declared) {
    if (n.children.empty()) return;   // half of the tree
    if (const Scope* const own = st.scope_for(&n)) scope = own;
    const auto read = [&](NodePtr& slot, const Node& wanted) {
        const NodePtr converted = with_converted_objects(*slot, wanted, st, scope, declared);
        bool of_objects = converted != nullptr;
        const NodePtr called = with_member_calls(converted ? *converted : *slot, st, scope, declared, &of_objects);
        if (!of_objects) return;   // a constant like any other, and not all calls have their function yet
        const SelectedDefinitionQuery calls = [&st](const Node& call, Scope* at) {
            return constexpr_definition_of_call(st, call, at);
        };
        EvalCtx ctx(st.target_info());
        ctx.leg = EnumLeg::Any;
        ctx.selected_definition = &calls;
        const FoldedValue v = eval(*called, 0, ctx);
        NodePtr value = v.kind == FoldedValue::Bool ? make_bool_lit(v.bool_val, *slot)
            : v.kind == FoldedValue::Int ? make_int_lit(st.target_info(), v.int_val, *slot, v.ity) : nullptr;
        if (!value) return;
        st.adopt_synth_node(std::move(slot));
        slot = std::move(value);
    };
    if (n.kind == NodeKind::ArrayType && n.children.size() >= 2 && n.children[1])
        unmark_names_of_the_template(*n.children[1], declared);
    if (n.kind == NodeKind::TemplateArgList) unmark_names_of_the_template(n, declared);
    if (n.kind == NodeKind::ArrayType && n.children.size() >= 2 && n.children[1] && may_read_an_object(*n.children[1]))
        read(n.children[1], *size_t_type_node(n, st.target_info()));
    if (n.kind == NodeKind::TemplateId && n.children.size() > 1 && n.children[0] && n.children[1]
        && n.children[1]->kind == NodeKind::TemplateArgList) {
        for (std::size_t i = 0; i < n.children[1]->children.size(); ++i) {
            NodePtr& arg = n.children[1]->children[i];
            if (!arg || !may_read_an_object(*arg)) continue;
            if (const Node* const wanted = integral_parameter_type(n, i, st, scope)) read(arg, *wanted);
        }
    }
    // `constexpr int k = v;`, `enum { e = v };`: the constants themselves.
    if (n.kind == NodeKind::VarDecl && n.children.size() > 2 && n.children[0] && n.children[2]
        && (constant || (value_category::is_const_qualified_type(n.children[0].get())
                         && !value_category::is_cv_qualified_type(n.children[0].get(), KeywordId::Volatile, {})))) {
        const Node* const wanted = nttp_param_builtin(*n.children[0]);
        NodePtr& init = n.children[2]->kind == NodeKind::InitList && n.children[2]->children.size() == 1
            ? n.children[2]->children[0] : n.children[2];
        if (wanted && int_kind_of(*wanted) && init && may_read_an_object(*init)) read(init, *wanted);
    }
    if (n.kind == NodeKind::Enumerator && n.children.size() > 1 && n.children[1] && may_read_an_object(*n.children[1])) {
        Node wanted;
        wanted.kind = NodeKind::BuiltinType;
        wanted.keyword_id = KeywordId::Int;
        read(n.children[1], wanted);
    }
    constant = n.kind == NodeKind::DeclModifierList
        && std::any_of(n.children.begin(), n.children.end(), [](const NodePtr& c) {
               return c && c->kind == NodeKind::TokenKw && c->keyword_id == KeywordId::Constexpr; });
    const std::size_t outside = declared.size();
    for (auto& c : n.children)
        if (c) convert_objects_to_constants(*c, st, scope, constant, declared);
    if (n.kind == NodeKind::Block || n.kind == NodeKind::FuncDef || n.kind == NodeKind::LambdaExpr
        || n.kind == NodeKind::ClassDecl || n.kind == NodeKind::ForStmt) declared.resize(outside);
    if ((n.kind == NodeKind::VarDecl || n.kind == NodeKind::ParamDecl) && n.children.size() > 1 && n.children[0]
        && n.children[1] && n.children[1]->kind == NodeKind::NameRef) declared.emplace_back(n.children[1]->text, &n);
}

void convert_objects_to_constants(Node& root, SymbolTable& st) {
    DeclaredTypes declared;
    convert_objects_to_constants(root, st, nullptr, /*constant=*/false, declared);
}

// Which function the operator in `sizeof(~e::a)` is depends on the place. A name that is not bound yet, `a` of a
// generic closure in `v` of `Iq<v>`, would be another one at the place of the argument.
static bool asks_the_place_for_an_operator(const Node& query) {
    const auto unbound = [](const auto& self, const Node& n) -> bool {
        if (n.kind == NodeKind::NameRef) return !n.resolved_decl;
        if (n.kind == NodeKind::QualifiedName)
            return !n.resolved_decl && (n.children.empty() || !n.children.back() || self(self, *n.children.back()));
        return std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) { return c && self(self, *c); });
    };
    const auto has_operator = [](const auto& self, const Node& n) -> bool {
        return n.kind == NodeKind::BinaryOp || n.kind == NodeKind::UnaryOp
            || std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) { return c && self(self, *c); });
    };
    return has_operator(has_operator, query) && !unbound(unbound, query);
}

static void fold_template_arg_constants_st(Node& n, SymbolTable& st, bool keep_deduced) {
    const DecltypeAnswersKept one_question;
    convert_objects_to_constants(n, st);
    const SizeofQuery q = [&st](const Node& query) {
        return ast_sizeof_query(query, st, asks_the_place_for_an_operator(query)
                                               ? g_arguments_written_in.value_or(nullptr) : nullptr);
    };
    const SelectedDefinitionQuery calls = [&st](const Node& call, Scope* scope) {
        return constexpr_definition_of_call(st, call, scope);
    };
    fold_template_arg_constants_q(n, st.target_info(), &q, &calls, nullptr, keep_deduced, &st);
    fold_concept_id_template_args(n, st);
}

void fold_template_arg_constants(Node& n, SymbolTable& st) {
    fold_template_arg_constants_st(n, st, /*keep_deduced=*/false);
}

void fold_template_arg_constants_of_known_type(Node& n, SymbolTable& st) {
    fold_template_arg_constants_st(n, st, /*keep_deduced=*/true);
}

// The same walk with no layout authority: with a null query the `_q`
// walker folds exactly what `fold_template_arg` folds and skips the
// #2452 default fold, and then normalizes each TemplateId post-order
// (#2058 N1) — one walker, so the #2698 reference-slot rule is in both.
void fold_template_arg_constants(Node& n, const target::TargetInfo& ti) {
    fold_template_arg_constants_q(n, ti, nullptr);
}

namespace {

NodePtr make_empty_block(const Node& src) {
    auto b = std::make_unique<Node>();
    b->kind = NodeKind::Block;
    b->start_loc = src.start_loc;
    b->end_loc = src.end_loc;
    return b;
}

// Is anything in a concept-id argument still dependent? A dependent NAME
// is not the only way ([temp.dep.expr]): `Addable<decltype(x)>` for a
// parameter `T x` names no template parameter, yet `decltype(x)` is
// type-dependent, and so is any variable whose declared type is. Folding
// such an argument in the pattern decided the concept for `T` itself and
// put that one answer into every instance.
void collect_requires_parameters(const Node& re, std::unordered_set<std::string_view>& own) {
    const Node* params = re.children.empty() ? nullptr : re.children[0].get();
    if (params && params->kind == NodeKind::ParenGroup) params = params->children.empty() ? nullptr : params->children[0].get();
    if (!params || params->kind != NodeKind::ParamList) return;
    for (const auto& p : params->children)
        if (p && p->children.size() > 1 && p->children[1]) own.insert(p->children[1]->text);
}

}  // namespace

bool concept_arg_is_dependent(const Node& n, const SymbolTable& st) {
    if (n.kind == NodeKind::RequiresExpr) {
        // `requires(T t) { t.a; }` with `T` put in: `t` is what the
        // expression declares, whatever its name was bound to in the pattern.
        std::unordered_set<std::string_view> own;
        collect_requires_parameters(n, own);
        const std::function<bool(const Node&)> names_own = [&](const Node& e) {
            return (e.kind == NodeKind::NameRef && own.count(e.text))
                || std::any_of(e.children.begin(), e.children.end(), [&](const NodePtr& c) { return c && names_own(*c); });
        };
        const std::function<bool(const Node&)> dependent = [&](const Node& e) {
            if (&e != &n && !names_own(e)) return concept_arg_is_dependent(e, st);
            return std::any_of(e.children.begin(), e.children.end(), [&](const NodePtr& c) { return c && dependent(*c); });
        };
        return dependent(n);
    }
    if (n.kind == NodeKind::DecltypeExpr) {
        if (decltype_is_type_dependent(n, &st)) return true;
        // (That no `z` and no `Q` of `with([](auto z) { using Q = decltype(z); return Q(z); })` has a type says nothing about it.)
        const std::function<bool(const Node&)> dependent = [&](const Node& e) {
            if (e.kind == NodeKind::LambdaExpr && semantics::is_generic_lambda(e)) return false;
            if (e.kind == NodeKind::NameRef || e.kind == NodeKind::DecltypeExpr) return concept_arg_is_dependent(e, st);
            return std::any_of(e.children.begin(), e.children.end(), [&](const NodePtr& c) { return c && dependent(*c); });
        };
        return std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) { return c && dependent(*c); });
    }
    if (n.kind == NodeKind::NameRef && n.resolved_decl
        && n.resolved_decl->ast_node) {
        const Node& an = *n.resolved_decl->ast_node;
        if ((an.kind == NodeKind::VarDecl || an.kind == NodeKind::ParamDecl
             || an.kind == NodeKind::FieldDecl)
            && !an.children.empty() && an.children[0]
            && tree_has_dependent_name_ref(*an.children[0])) {
            return true;
        }
        // `using B = decltype(id(x));` of the pattern: the body of an instance names its own `B` later.
        const Node* const target = n.resolved_decl->is_template ? nullptr : ast_helpers::alias_target_of(an);
        if (target && target != &n) return concept_arg_is_dependent(*target, st);
    }
    for (const auto& c : n.children) {
        if (c && concept_arg_is_dependent(*c, st)) return true;
    }
    return false;
}

namespace {

// Set while the bodies of instances are read, and while the tree is the one
// the lowering is about to read.
thread_local bool g_if_constexpr_in_instance = false;
thread_local bool g_if_constexpr_final = false;
// Set for the question what a condition would be if this fold were the last one (`waiting_arm`).
thread_local bool g_if_constexpr_so_far = false;
// Set for the fold of an instance just made: its classes are not made yet, so a concept is only asked so far.
thread_local bool g_if_constexpr_first = false;
// The folds that took an arm which was waiting: nobody has asked for its instances.
thread_local long g_waiting_arms_taken = 0;

// The innermost scope of the variables and members `n` names: `u` of `noexcept(u.f())`.
const Scope* scope_of_locals_in(const Node& n, const Scope* scope) {
    if (n.kind == NodeKind::NameRef && n.resolved_decl && n.resolved_decl->kind == DeclKind::Variable
        && n.resolved_decl->owning_scope) {
        const Scope* const own = n.resolved_decl->owning_scope;
        for (const Scope* s = own; s; s = s->parent)
            if (s == scope) return own;
    }
    for (const auto& c : n.children)
        if (c) scope = scope_of_locals_in(*c, scope);
    return scope;
}

// Does the text of the template `d`, and of each template it names, tell its value or its base by a builtin trait
// (`builtin`), as the text of `is_same_v` does? One with a specialization may choose it by the members of a class that
// is still to be made: `template <class T> constexpr bool sized<T, void_t<decltype(declval<T&>().size())>> = true;`.
bool compares_types(const Declaration* d, const SymbolTable& st, bool& builtin, int depth = 0);
bool compares_types(const Node& n, const Declaration& in, const SymbolTable& st, bool& builtin, int depth) {
    switch (n.kind) {
        case NodeKind::FuncDef: case NodeKind::FuncDecl: return true;   // no value of a trait
        case NodeKind::RequiresExpr: case NodeKind::DecltypeExpr: case NodeKind::MemberAccess: return false;
        case NodeKind::CallExpr: {
            const Node* const callee = n.children.empty() ? nullptr : n.children[0].get();
            if (!callee || callee->kind != NodeKind::NameRef || callee->text.rfind("__is_", 0) != 0) return false;
            builtin = true;
            break;
        }
        case NodeKind::TemplateId: {
            const Node* const head = n.children.empty() ? nullptr : n.children[0].get();
            const Declaration* named = head && head->kind == NodeKind::NameRef ? head->resolved_decl : nullptr;
            for (const Scope* s = in.owning_scope; !named && head && head->kind == NodeKind::NameRef && s; s = s->parent)
                if (const auto* found = s->find_direct(head->text)) named = found->size() == 1 ? found->front() : nullptr;
            if (!compares_types(named, st, builtin, depth + 1)) return false;
            break;
        }
        default: break;
    }
    return std::all_of(n.children.begin(), n.children.end(),
                       [&](const NodePtr& c) { return !c || compares_types(*c, in, st, builtin, depth); });
}
bool compares_types(const Declaration* d, const SymbolTable& st, bool& builtin, int depth) {
    return d && d->is_template && depth < 6 && d->template_decl_node && !d->template_decl_node->children.empty()
        && st.specializations_of(d).empty()
        && compares_types(*d->template_decl_node->children.back(), *d, st, builtin, depth);
}

// The value of the requirement `n` in an instance that is new, where every name in it has its type already.
bool requirement_so_far(const Node& n, SymbolTable& st, const Scope* scope, bool& taken) {
    if (tree_has_dependent_name_ref(n) || concept_arg_is_dependent(n, st)) return false;
    const ConstraintResult result = evaluate_constraint(n, {}, {}, st, scope);
    if (result.undecided || result.ill_formed) return false;
    taken = result.satisfied;
    return true;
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
//   * a bare `requires { … }` is read in an INSTANCE only: its
//     dependent-ness is carried by the TYPES of the names in its body,
//     which `tree_has_dependent_name_ref` cannot see, so a pattern could
//     not be told from an instance. "Unsatisfied" is a proof; the
//     permissive "satisfied" counts at the last pass, where the lowering
//     would answer the same.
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
        case NodeKind::NameRef: {
            const Node* const value = g_if_constexpr_in_instance ? requirement_behind_constant(n) : nullptr;
            if (!value) return false;
            const ConstraintResult r = evaluate_constraint(*value, {}, {}, st, n.resolved_decl->owning_scope);
            taken = r.satisfied;
            return !r.undecided;
        }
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
        case NodeKind::QualifiedName: {
            if (tree_has_dependent_name_ref(n)
                || concept_arg_is_dependent(n, st)) return false;
            // Instantiated trait-member conditions are expressions, not
            // concept-ids. Reuse the constraint folder's three-valued
            // result; an unread member must not discard either arm.
            const ConstraintResult result = evaluate_constraint(n, {}, {}, st, scope);
            if (result.undecided || result.ill_formed) return false;
            taken = result.satisfied;
            return true;
        }
        case NodeKind::RequiresExpr: {
            if (!g_if_constexpr_in_instance || tree_has_dependent_name_ref(n)) return false;
            const ConstraintResult result = evaluate_constraint(n, {}, {}, st, scope);
            if (result.undecided || (result.satisfied && !g_if_constexpr_final && !g_if_constexpr_so_far)) return false;
            taken = result.satisfied;
            return true;
        }
        case NodeKind::NoexceptExpr: {
            if (!g_if_constexpr_in_instance || !g_if_constexpr_final || tree_has_dependent_name_ref(n)
                || names_undeduced_variable(n)) return false;
            const std::optional<bool> value =
                evaluate_instance_exception_condition(n, st, scope_of_locals_in(n, scope), /*settle=*/true, /*waits=*/true);
            if (value) taken = *value;
            return value.has_value();
        }
        // `__is_same(L, List<>)`, `is_same_v<L, List<>>`: later folds decide, but the other arm must not ask for its
        // instances till then, `count<typename Tail<L>::type>()` for one.
        case NodeKind::CallExpr: {
            const Node* const callee = n.children.empty() ? nullptr : n.children[0].get();
            if (!g_if_constexpr_so_far || !callee || callee->kind != NodeKind::NameRef || callee->text.rfind("__is_", 0) != 0)
                return false;
            return requirement_so_far(n, st, scope, taken);
        }
        case NodeKind::TemplateId:
            if (tree_has_dependent_name_ref(n)
                || concept_arg_is_dependent(n, st)) return false;
            if (evaluate_concept_id_to_bool(n, st, scope, taken)) return true;
            if (g_if_constexpr_so_far && !n.children.empty()) {
                const Node* const head = n.children[0]->kind == NodeKind::QualifiedName ? n.children[0]->children.back().get() : n.children[0].get();
                bool builtin = false;
                return head && head->kind == NodeKind::NameRef && compares_types(head->resolved_decl, st, builtin) && builtin
                    && requirement_so_far(n, st, scope, taken);
            }
            return false;
        default:
            return false;
    }
}

// Does `n` — a template argument — have the logical shape of a
// constraint over at least one concept-id whose head the resolver PINNED
// to a concept (`C<X>`, `!C<X>`, `C<X> && D<Y>`, parenthesised)? Only
// pinned heads: a class or variable template-id is never asked.
bool is_concept_id_expression(const Node& n) {
    switch (n.kind) {
        case NodeKind::ParenExpr:
            return n.children.size() == 1 && n.children[0]
                && is_concept_id_expression(*n.children[0]);
        case NodeKind::UnaryOp:
            return n.punct_id == PunctuatorId::LogicalNot
                && n.children.size() == 1 && n.children[0]
                && is_concept_id_expression(*n.children[0]);
        case NodeKind::BinaryOp:
            if (n.punct_id != PunctuatorId::LogicalAnd
                && n.punct_id != PunctuatorId::LogicalOr) {
                return false;
            }
            return n.children.size() == 2 && n.children[0] && n.children[1]
                && (is_concept_id_expression(*n.children[0])
                    || is_concept_id_expression(*n.children[1]));
        case NodeKind::TemplateId: {
            if (n.children.empty() || !n.children[0]) return false;
            const Node& head = *n.children[0];
            const Declaration* d = head.resolved_decl;
            if (!d && head.kind == NodeKind::QualifiedName
                && !head.children.empty() && head.children.back()) {
                d = head.children.back()->resolved_decl;
            }
            return d && d->kind == DeclKind::Concept;
        }
        case NodeKind::RequiresExpr:
        case NodeKind::NoexceptExpr:
            return true;
        default:
            return false;
    }
}

// wave-d10 residue b3 2997f — a concept-id is a prvalue of type bool
// ([temp.names]), so as a template ARGUMENT (`cond<Addable<L>, Y, N>`,
// `cond<!Addable<int>, Y, N>`) it denotes its value, exactly as
// `cond<sizeof(L) == 7, Y, N>` denotes `false`. The literal folder above
// cannot read a concept-id, so the argument reached the key as written:
// `cond<Addable<L>, Y, N>` matched no `cond<false, T, F>` partial
// specialisation and took the primary, and `!Addable<int>` was left a
// live expression the key could not spell. Decide it with the verdict
// `if constexpr` folding uses (`constraint_condition_verdict`, through
// `evaluate_concept_id_to_bool`), and only when it is definitive: a
// still-dependent argument (a pattern's `cond<C<T>, …>`) and an
// undecidable one stay as written. The heads are pinned, so the
// verdict is asked from the global scope. Any TemplateArgList is
// folded, an owned one or a bare holder (the pick's argument copies,
// `evaluate_arg_copies`); answers whether `n` is a list that changed.
// #3154 — the same verdict for every concept-id sub-expression of an
// ARRAY BOUND (`int a[Yes<int> + 1];`, `int g[n::Big<long>];`): a
// concept-id is a prvalue of type bool and a constant expression
// ([temp.names]/9), so the bound is a converted constant expression of
// type size_t ([dcl.array]/1), but neither the IR folder nor the layout
// engine reads a concept-id and the bound was refused as non-constant.
// Each maximal concept-id expression becomes its literal; anything the
// verdict cannot decide stays as written. Answers whether one did.
bool fold_concept_ids_in_bound(NodePtr& slot, SymbolTable& st) {
    if (NodePtr v = fold_concept_id_argument(*slot, st)) {
        slot = std::move(v);
        return true;
    }
    bool folded = false;
    for (auto& c : slot->children) {
        if (c && fold_concept_ids_in_bound(c, st)) folded = true;
    }
    return folded;
}

// d15 — an array bound is reduced to its VALUE, a bare literal: the
// bound is a converted constant expression of type size_t and part of
// the type ([dcl.array]/1), so `int[1 + 1]`, `int[one + 1]`,
// `int[Yes<int> + 1]` and `int[2u]` all ARE `int[2]`. Every reader that
// compares two types (the specialisation matcher, `__is_same`, the
// partial-spec deducer in strict mode, the structural identity) reads a
// bound by its spelling, so they took the primary for any bound not
// written as a bare literal. A dependent bound (`T[N + 1]` in a
// pattern) and one the folder cannot evaluate (`int a[n]` over a
// runtime `n`) stay as written; a concept-id the verdict could not
// decide keeps the `true + 1` form both value folders read (#3154).
// `sizeof` / `alignof` of a class is asked of the record engine, as
// `fold_template_arg_constants` does for a non-type argument.
//
// #3167 — a constexpr function called WITH arguments (`int[twice(1)]`,
// a loop in its body included) and an immediately-invoked captureless
// lambda (`int[([] { return 2; }())]`) are run as the noexcept
// condition runs them (#2945): a bound is a VALUE question, never a
// spelling, so the call-argument leg is on here. The arguments are
// evaluated with this target's `sizeof` (`int[twice(sizeof(long))]`
// is `int[8]`, and `int[16]` on x86_64). The bound replaced is parked
// in the symbol table, not destroyed: a lambda in it has a closure
// class and scopes that point into it.
namespace {
// #1840 — does the bound hold an operator over enumeration operands that
// may call a user operator function argument-dependent lookup does not
// find (`M::operator|(N2::F, N2::F)` for `N2::C | N2::D` written in `M`)?
// Before resolution nothing is pinned and the folder can only see the
// enumeration's own namespace; such a bound is left to lowering, which
// reads the resolver's pin. So is one with an operator declared later,
// which counts in the instance of a template.
bool bound_may_call_unseen_operator(const Node& e, const SymbolTable& st) {
    if ((e.kind == NodeKind::BinaryOp || e.kind == NodeKind::UnaryOp) && !e.resolved_decl
        && !provable_user_operator(e, nullptr, 0)) {
        std::vector<OperandShape> ops;
        bool any_enum = false;
        for (const auto& c : e.children) {
            ops.push_back(operand_shape(c.get(), nullptr, 1));
            any_enum = any_enum || ops.back().kind == OperandShape::Enum;
        }
        const std::string_view op = punct_spelling(e.punct_id);
        if (any_enum && !op.empty()
            && some_namespace_declares_viable_operator(st.root(), e, ops,
                                                       "operator" + std::string(op), /*later_too=*/true))
            return true;
    }
    for (const auto& c : e.children)
        if (c && bound_may_call_unseen_operator(*c, st)) return true;
    return false;
}
}  // namespace

void reduce_bound_to_value(NodePtr& bound, SymbolTable& st) {
    if (bound->kind == NodeKind::IntegerLit && bound->type_modifiers == 0) {
        return;
    }
    if (bound->is_dependent || tree_has_dependent_name_ref(*bound)) return;
    if (bound_may_call_unseen_operator(*bound, st)) return;
    const SizeofQuery q = [&st](const Node& query) {
        return ast_sizeof_query(query, st, nullptr);
    };
    EvalCtx ctx(st.target_info());
    const SelectedDefinitionQuery calls = [&st](const Node& call, Scope* from) {
        return constexpr_definition_of_call(st, call, from);
    };
    ctx.sizeof_query = &q;
    ctx.selected_definition = &calls;
    // The bound's VALUE, an enumerator's included (`int[e2]` is
    // `int[2]`): it is a size, never an argument keyed by its spelling.
    ctx.leg = EnumLeg::Any;
    const FoldedValue v = eval(*bound, 0, ctx);
    long long value = 0;
    if (v.kind == FoldedValue::Bool) {   // `int[Yes<int>]`
        value = v.bool_val ? 1 : 0;
    } else if (v.kind == FoldedValue::Int && v.int_val >= 0) {
        value = v.int_val;
    } else {
        return;
    }
    auto lit = std::make_unique<Node>();
    lit->kind = NodeKind::IntegerLit;
    lit->int_value = value;
    lit->start_loc = bound->start_loc;
    lit->end_loc = bound->end_loc;
    st.adopt_synth_node(std::move(bound));
    bound = std::move(lit);
}

bool calls_a_selected_function(const Node& e) {
    return e.kind == NodeKind::CallExpr
        || ((e.kind == NodeKind::BinaryOp || e.kind == NodeKind::UnaryOp || e.kind == NodeKind::SubscriptExpr) && e.resolved_decl)
        || std::any_of(e.children.begin(), e.children.end(), [](const NodePtr& c) { return c && calls_a_selected_function(*c); });
}

// In its own list an enumerator has the type of its initializer ([dcl.enum]/5): no operator of the enumeration takes it.
bool names_enumerator_of(const Node& e, const Node& list) {
    const Declaration* const d = enumerator_decl(e);
    return (d && d->enum_decl_node == &list) || std::any_of(e.children.begin(), e.children.end(), [&](const NodePtr& c) {
        return c && names_enumerator_of(*c, list); });
}

void fold_declared_sizes(Node& n, SymbolTable& st, const Node* list = nullptr) {
    if (n.kind == NodeKind::TemplateDecl && !n.children.empty() && n.children[0] && !n.children[0]->children.empty()) return;
    const bool enumerator = n.kind == NodeKind::Enumerator;
    if (enumerator || n.kind == NodeKind::ArrayType || n.kind == NodeKind::BitFieldDecl) {
        const std::size_t at = n.kind == NodeKind::BitFieldDecl && n.children.size() > 2 ? 2 : 1;
        NodePtr* const e = n.children.size() > at && n.children[at] ? &n.children[at] : nullptr;
        if (e && calls_a_selected_function(**e) && !(enumerator && list && names_enumerator_of(**e, *list))) {
            if (!enumerator) {
                reduce_bound_to_value(*e, st);
            } else if (NodePtr value = tree_has_dependent_name_ref(**e) ? nullptr : fold_template_arg(**e, st)) {
                st.adopt_synth_node(std::move(*e));
                *e = std::move(value);
            }
        }
    }
    for (const auto& c : n.children)
        if (c) fold_declared_sizes(*c, st, n.kind == NodeKind::EnumDecl ? &n : list);
}

// d15 — the operator shapes a non-type template argument written around
// a concept-id takes (`array<int, Big<char> + 4>`, `Y<(C<int>) * 2>`):
// only these are walked for a concept-id SUB-expression, never a type
// argument (a type-constraint `C<int> auto` names a concept too).
// So is a conversion (`kind K = kind(sized<S, I>)`, `static_cast<kind>(…)`).
bool is_operator_expression(const Node& n) {
    if (n.kind == NodeKind::CallExpr) {
        const Node* const callee = n.children.empty() ? nullptr : n.children[0].get();
        const Declaration* const to = callee ? callee->resolved_decl : nullptr;
        return to ? to->kind == DeclKind::Type || to->kind == DeclKind::TypeAlias
                  : callee && callee->kind == NodeKind::BuiltinType;
    }
    return n.kind == NodeKind::BinaryOp || n.kind == NodeKind::UnaryOp || n.kind == NodeKind::TernaryExpr
           || n.kind == NodeKind::ParenExpr || n.kind == NodeKind::CastExpr || n.kind == NodeKind::NamedCast;
}

// `Bo<noexcept(m())>` in a class template may mean another `m` in each instance, though no name in it
// is dependent: `in_template` leaves such an argument to them.
bool fold_concept_id_template_args_rec(Node& n, SymbolTable& st, bool in_template = false) {
    in_template = in_template || n.kind == NodeKind::TemplateDecl;
    std::optional<ArgumentsWrittenIn> here;
    if (const Scope* const own = st.scope_for(&n)) here.emplace(own);
    if (n.kind == NodeKind::ArrayType && n.children.size() >= 2
        && n.children[1]) {
        fold_concept_ids_in_bound(n.children[1], st);
        reduce_bound_to_value(n.children[1], st);
    }
    // The width of a bit-field, `[type, name, width, init?]` or `[type, width]`.
    if (n.kind == NodeKind::BitFieldDecl) {
        const std::size_t at = n.children.size() > 2 ? 2 : 1;
        if (n.children.size() > at && n.children[at]) reduce_bound_to_value(n.children[at], st);
    }
    bool list_changed = false;
    for (auto& c : n.children) {
        if (c && fold_concept_id_template_args_rec(*c, st, in_template)) list_changed = true;
    }
    // An integral parameter reads `true` / `false` as `1` / `0` (#2058).
    if (n.kind == NodeKind::TemplateId && list_changed) {
        normalize_fixed_nttp_args(st.target_info(), n);
    }
    if (n.kind != NodeKind::TemplateArgList) return false;
    bool changed = false;
    for (auto& a : n.children) {
        if (!a || (in_template && holds_an_operand(*a))) continue;
        if (NodePtr v = fold_concept_id_argument(*a, st)) {
            a = std::move(v);
            changed = true;
        } else if (is_operator_expression(*a)
                   && fold_concept_ids_in_bound(a, st)) {
            // `Big<char> + 4` reads `false + 4`; the literal folder
            // (`fold_template_arg_constants`) gives it its value.
            if (a->kind == NodeKind::TernaryExpr)
                if (NodePtr v = try_fold_constant(*a, st, &st.root())) a = std::move(v);
            changed = true;
        }
    }
    return changed;
}
void fold_concept_id_template_args(Node& n, SymbolTable& st) {
    fold_concept_id_template_args_rec(n, st);
}

}  // namespace

// Contract in fold_constants.h.
void fold_declared_sizes(Node& root, InstanceRegistry& registry, SymbolTable& st) {
    fold_declared_sizes(root, st);
    for (const auto& instance : registry.entries())
        if (instance && instance->tree && !instance->pruned) fold_declared_sizes(*instance->tree, st);
}

void fold_concept_id_args(Node& root, SymbolTable& st) {
    fold_concept_id_template_args(root, st);
}

// `noexcept(std::vector<int>())`, `requires { sizeof(Bx<int>); }`: the classes a value depends on
// are made here ([temp.inst]/2), where one can be. False when no class is named.
static bool make_classes_named_in(const Node& n, SymbolTable& st) {
    bool made = n.kind == NodeKind::TemplateId && class_instance_for_layout(n, st);
    for (const auto& c : n.children)
        if (c && make_classes_named_in(*c, st)) made = true;
    return made;
}

// `noexcept(u.f())`, `requires { u.f(); }` in the body of an instance: a name there is not bound
// yet, or has no type yet (`auto u = g(t);`). Which `f` is meant shows with the type of `u`.
// Nor has `this`, or the name of a member function, while `scope`, the place in the body, is null.
static bool operand_without_a_type(const Node& n, SymbolTable& st, const Scope* scope,
                                   std::unordered_set<std::string_view> own = {}) {
    if (n.kind == NodeKind::ThisExpr) return !scope;
    if (n.kind == NodeKind::RequiresExpr) collect_requires_parameters(n, own);
    for (std::size_t i = 0; i < n.children.size(); ++i) {
        const Node* const c = n.children[i].get();
        if (!c || (c->kind == NodeKind::ParamList && n.kind != NodeKind::FunctionType)) continue;
        const bool names_a_function_or_member = (n.kind == NodeKind::CallExpr && i == 0)
            || ((n.kind == NodeKind::MemberAccess || n.kind == NodeKind::QualifiedName) && i > 0);
        if (c->kind == NodeKind::NameRef && !own.count(c->text)) {
            const Declaration* const d = c->resolved_decl;
            if (!d && !names_a_function_or_member) return true;
            if (!scope && n.kind == NodeKind::CallExpr
                && (!d || (d->kind == DeclKind::Function && d->owning_scope && d->owning_scope->kind == ScopeKind::Class))) return true;
            if (d && d->kind == DeclKind::Variable && d->owning_scope && d->owning_scope->kind != ScopeKind::Namespace
                && d->owning_scope->kind != ScopeKind::Global) {
                const NodePtr type = infer_unevaluated_type(*c, st, d->owning_scope);
                if (!type || type_contains_auto_anchor(*type)) return true;
            }
        }
        if (operand_without_a_type(*c, st, scope, own)) return true;
    }
    return false;
}


// `Ct<B>` with a local `using B = decltype(id(x));`, in the body of an instance before its names are bound.
static bool names_nothing_bound(const Node& n) {
    if (n.kind == NodeKind::NameRef) return !n.resolved_decl;
    if (n.kind == NodeKind::NoexceptExpr || n.kind == NodeKind::RequiresExpr) return false;   // `operand_without_a_type`
    const bool member = n.kind == NodeKind::QualifiedName || n.kind == NodeKind::MemberAccess;
    for (std::size_t i = 0; i < (member ? 1 : n.children.size()); ++i) {
        const Node* const c = n.children[i].get();
        const bool called = n.kind == NodeKind::CallExpr && i == 0 && c && c->kind == NodeKind::NameRef;
        if (c && !called && names_nothing_bound(*c)) return true;
    }
    return false;
}

ArgumentsWrittenIn::ArgumentsWrittenIn(const Scope* scope) : saved_(std::exchange(g_arguments_written_in, scope)) {}
ArgumentsWrittenIn::~ArgumentsWrittenIn() { g_arguments_written_in = saved_; }

NodePtr fold_concept_id_argument(const Node& arg, SymbolTable& st) {
    if (!is_concept_id_expression(arg) || tree_has_dependent_name_ref(arg)) return nullptr;
    const Scope* const at = g_arguments_written_in.value_or(&st.root());
    // A member is still the one of the pattern, or its type is not known.
    const bool dependent = concept_arg_is_dependent(arg, st);
    const bool unbound = !at && names_nothing_bound(arg);
    if (dependent || unbound || (holds_an_operand(arg) && operand_without_a_type(arg, st, at))) {
        if (!dependent || holds_an_operand(arg)) note_argument_without_a_type();   // the instance asks again
        return nullptr;
    }
    bool value = false;
    const struct AsInstance {   // no later pass asks for the argument again
        bool in_instance = std::exchange(g_if_constexpr_in_instance, true);
        bool final = std::exchange(g_if_constexpr_final, true);
        ~AsInstance() {
            g_if_constexpr_in_instance = in_instance;
            g_if_constexpr_final = final;
        }
    } decided_now;
    const Scope& from = *scope_of_locals_in(arg, at ? at : &st.root());
    // A concept-id alone is asked again where the request is filed; `C<T> && D<T>` has no name to file.
    const bool without_name = holds_an_operand(arg) || arg.kind != NodeKind::TemplateId;
    // `derived_from<category_of<I>, contiguous_iterator_tag>` had no value 170 times within one question, for the
    // category of an iterator whose class was not made yet: it has none until another instance is known.
    struct WithoutValue {
        unsigned long question = 0;
        std::size_t instances = 0;
        struct Rests { bool on_a_class, on_a_guess, on_a_type; };
        std::unordered_map<std::string, Rests> known;
    };
    static thread_local WithoutValue asked;
    const auto instances = [&] { return st.instance_registry() ? st.instance_registry()->entries().size() : 0; };
    std::string key;
    if (const unsigned long question = DecltypeAnswersKept::question()) {
        if (asked.question != question || asked.instances != instances()) asked = {question, instances(), {}};
        for (const void* const part : {static_cast<const void*>(&st), static_cast<const void*>(&from),
                                       static_cast<const void*>(current_substitution_scope())})
            key += std::to_string(reinterpret_cast<std::uintptr_t>(part)) + ',';
        append_structural_key(arg, key);
        if (const auto kept = asked.known.find(key); kept != asked.known.end()) {
            if (kept->second.on_a_class) note_class_request_waited_for();
            if (kept->second.on_a_guess) note_undecided_alias_pick();
            if (kept->second.on_a_type) note_argument_without_a_type();
            return nullptr;
        }
    }
    const long cuts = cut_evaluation_count(), waits = class_requests_waited_for(), guesses = undecided_alias_pick_count(),
               calls = g_calls_left_to_the_backend, types = arguments_without_a_type();
    if (!constraint_condition_verdict(arg, st, &from, value)
        && !(make_classes_named_in(arg, st) && constraint_condition_verdict(arg, st, &from, value))) {
        if (without_name) note_argument_without_a_type();
        if (!key.empty() && asked.question == DecltypeAnswersKept::question() && asked.instances == instances()
            && cuts == cut_evaluation_count() && calls == g_calls_left_to_the_backend)
            asked.known.insert({std::move(key), {waits != class_requests_waited_for(), guesses != undecided_alias_pick_count(),
                                                 types != arguments_without_a_type()}});
        return nullptr;
    }
    return make_bool_lit(value, arg);
}

namespace {

void collect_subtree(const Node& n, std::unordered_set<const Node*>& out) {
    out.insert(&n);
    for (const auto& c : n.children) {
        if (c) collect_subtree(*c, out);
    }
}

// #3152 — set while the statements being folded belong to a template
// INSTANCE: a discarded statement there is not instantiated, so the
// closures of the lambdas in it are never built ([stmt.if]/2). Outside a
// templated entity a discarded statement is still fully checked, and its
// closures are lowered for their diagnostics (#1735 c8 r4).

void note_lambda_tags(const Node& n, SymbolTable& st) {
    if (n.kind == NodeKind::LambdaExpr && !n.text.empty()) {
        st.discarded_lambda_tags.insert(std::string(n.text));
    }
    for (const auto& c : n.children) {
        if (c) note_lambda_tags(*c, st);
    }
}

}  // namespace

thread_local DiscardedStatements* DiscardedStatements::current_ = nullptr;

DiscardedStatements::DiscardedStatements(SymbolTable& st) : st_(st), outer_(current_) {
    if (!outer_) current_ = this;
}

DiscardedStatements::~DiscardedStatements() {
    if (outer_) return;
    current_ = nullptr;
    if (trees_.empty()) return;
    std::unordered_set<const Node*> freed;
    for (const NodePtr& t : trees_) collect_subtree(*t, freed);
    st_.forget_freed_nodes(freed);
}

void DiscardedStatements::add(NodePtr tree) {
    // #3152 — in an instance, the closures of the lambdas that die here
    // are built by nothing in this arm any more.
    if (g_if_constexpr_in_instance) note_lambda_tags(*tree, current_->st_);
    current_->trees_.push_back(std::move(tree));
}

namespace {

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
std::optional<bool> literal_verdict(const NodePtr& folded) {
    if (!folded) return std::nullopt;
    if (folded->kind == NodeKind::BoolLit) return folded->keyword_id == KeywordId::True;
    return folded->kind == NodeKind::IntegerLit && folded->int_value != 0;
}

// #1478 — the condition with the size of a CLASS (`sizeof(U) > 100`)
// read from the layout authority; a dependent or incomplete operand
// stays unknown.
std::optional<bool> sized_condition(const Node& if_stmt, SymbolTable& st, const Scope* scope) {
    const Scope* own = st.scope_for(&if_stmt);
    const SizeofQuery size_of = [&](const Node& query) {
        return ast_sizeof_query(query, st, own ? own : scope);
    };
    EvalCtx ctx(st.target_info());
    ctx.leg = EnumLeg::Any;     // `Op::Add == Op::Mul` is a value, and no key
    ctx.sizeof_query = &size_of;
    ctx.leg = EnumLeg::Any;   // a value question: `K == Kind::list` is decided here too
    const FoldedValue v = eval(*if_stmt.children[0], 0, ctx);
    if (v.kind == FoldedValue::Bool) return v.bool_val;
    if (v.kind == FoldedValue::Int) return v.int_val != 0;
    return std::nullopt;
}

bool holds_requirement(const Node& condition) {
    return condition.kind == NodeKind::RequiresExpr
        || std::any_of(condition.children.begin(), condition.children.end(),
                       [](const NodePtr& c) { return c && holds_requirement(*c); });
}

bool rewrite_if_constexpr_child(NodePtr& slot, SymbolTable* st,
                                 const Scope* scope, const target::TargetInfo& ti) {
    Node& c = *slot;
    if (c.kind != NodeKind::IfStmt
        || c.keyword_id != KeywordId::Constexpr) return false;
    if (c.children.size() < 2) return false;
    std::optional<bool> known = literal_verdict(try_fold_constant(*c.children[0], ti));
    if (!known && !st) return false;
    // Only in an instance: in an ordinary function the discarded arm is
    // still checked ([stmt.if]/2), by lowering it.
    if (!known && g_if_constexpr_in_instance) known = sized_condition(c, *st, scope);
    if (!known) {
        // The condition scope is the IfStmt's own when it opened one
        // (`if constexpr (init; cond)` — scope_builder binds it).
        const Scope* cond_scope = scope;
        if (Scope* s = st->scope_for(&c)) cond_scope = s;
        bool verdict = false;
        if (g_if_constexpr_first || !constraint_condition_verdict(*c.children[0], *st, cond_scope, verdict)) {
            const auto waited = std::exchange(c.int_value, 0);
            if (g_if_constexpr_in_instance && !g_if_constexpr_final
                && (g_if_constexpr_first || holds_requirement(*c.children[0]))) {
                const bool before = std::exchange(g_if_constexpr_so_far, true);
                if (constraint_condition_verdict(*c.children[0], *st, cond_scope, verdict)) c.int_value = verdict ? 2 : 1;
                g_if_constexpr_so_far = before;
            }
            if (waited != 0 && c.int_value != waited) ++g_waiting_arms_taken;
            return false;
        }
        known = verdict;
    }
    const bool taken = *known;
    if (waiting_arm(c) == (taken ? 1 : 2)) ++g_waiting_arms_taken;
    NodePtr kept;
    if (taken) {
        kept = std::move(c.children[1]);
    } else if (c.children.size() >= 3) {
        kept = std::move(c.children[2]);
    } else {
        kept = make_empty_block(c);
    }
    // Everything still hanging off the IfStmt (the condition, the
    // discarded arm, and the IfStmt itself) dies at the end of this fold.
    if (st) DiscardedStatements::add(std::move(slot));
    slot = std::move(kept);
    return true;
}

// Whether it folded something.
// A member template of an instance waits for its own arguments: `requires { from(p); }` with a `Y* p` has no answer there,
// and nothing in the names of its body says so.
bool is_template_of_its_own(const Node& n) {
    return n.kind == NodeKind::TemplateDecl && !n.children.empty() && n.children[0]
        && n.children[0]->kind == NodeKind::TemplateParamList && !n.children[0]->children.empty();
}

bool evaluate_if_constexpr_rec(Node& n, SymbolTable* st,
                                const Scope* scope, const target::TargetInfo& ti) {
    if (g_if_constexpr_in_instance && is_template_of_its_own(n)) {
        g_if_constexpr_in_instance = false;
        const bool folded = evaluate_if_constexpr_rec(n, st, scope, ti);
        g_if_constexpr_in_instance = true;
        return folded;
    }
    bool folded = false;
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
    const std::size_t waits = waiting_arm(n);
    for (std::size_t i = 0; i < n.children.size(); ++i) {
        while (n.children[i] && (i == 0 || i != waits)
               && rewrite_if_constexpr_child(n.children[i], st, here, ti)) {
            folded = true;
        }
    }
    for (std::size_t i = 0; i < n.children.size(); ++i) {
        if (n.children[i] && (i == 0 || i != waits)) folded |= evaluate_if_constexpr_rec(*n.children[i], st, here, ti);
    }
    return folded;
}

// The conditions in the tree of an instance. A waiting arm that turns out to be the one is scanned like a new body.
bool evaluate_if_constexpr_in(Instance& inst, SymbolTable& st) {
    const bool saved = std::exchange(g_if_constexpr_in_instance, true);
    const long before = g_waiting_arms_taken;
    const bool folded = evaluate_if_constexpr_rec(*inst.tree, &st, nullptr, st.target_info());
    if (g_waiting_arms_taken != before) inst.scan_done = false;
    g_if_constexpr_in_instance = saved;
    return folded;
}

// The same in the functions of an instance whose return type is still to be deduced.
bool settle_undeduced_functions(Node& n, SymbolTable& st) {
    if (is_template_of_its_own(n)) return false;
    if (n.kind == NodeKind::FuncDef && !n.children.empty() && n.children[0]
        && type_contains_auto_anchor(*n.children[0]))
        return evaluate_if_constexpr_rec(n, &st, nullptr, st.target_info());
    bool folded = false;
    for (auto& c : n.children)
        if (c) folded |= settle_undeduced_functions(*c, st);
    return folded;
}

}  // namespace

void evaluate_if_constexpr(Node& n, SymbolTable& st_ref) {
    SymbolTable* st = &st_ref;
    const target::TargetInfo& ti = st_ref.target_info();
    // Root tree: start at the global scope. This mirrors the lowerer,
    // which for a root-tree FuncDef gets a real `scope_for(&fn_ast)`
    // and refines from there; the walk below refines the same way at
    // every node that carries a binding.
    const Scope* start = nullptr;
    if (st) start = &st->root();
    DiscardedStatements discarded(st_ref);
    evaluate_if_constexpr_rec(n, st, start, ti);
}

std::optional<bool> if_constexpr_condition(const Node& if_stmt, SymbolTable& st,
                                           const Scope* scope) {
    if (if_stmt.children.size() < 2 || !if_stmt.children[0]) return std::nullopt;
    return sized_condition(if_stmt, st, scope);
}

static void evaluate_if_constexpr_in_instances(InstanceRegistry& registry, SymbolTable& st_ref, std::size_t from);

// While one is alive, a fold is the last one, or it is not; in the second case a later one may answer.
struct IfConstexprPass {
    IfConstexprPass(bool last, bool a_later_one_answers)
        : final(std::exchange(g_if_constexpr_final, last)), later(a_later_one_answers) {}
    ~IfConstexprPass() { g_if_constexpr_final = final; }
    const bool final;
    const ALaterFoldAnswers later;
};

void evaluate_if_constexpr_of_new_instance(Instance& inst, SymbolTable& st) {
    const IfConstexprPass pass(false, true);
    DiscardedStatements discarded(st);
    const bool before = std::exchange(g_if_constexpr_first, true);
    evaluate_if_constexpr_in(inst, st);
    g_if_constexpr_first = before;
}

void evaluate_if_constexpr_with_instances(Node& root,
                                          InstanceRegistry& registry,
                                          SymbolTable& st, bool final_pass) {
    const IfConstexprPass pass(final_pass, !final_pass);
    fold_noexcept_operator_in_instances(registry, st, 0, &root);
    DiscardedStatements discarded(st);
    evaluate_if_constexpr(root, st);
    evaluate_if_constexpr_in_instances(registry, st, 0);
}

void evaluate_if_constexpr_in_registry_tail(InstanceRegistry& registry,
                                            SymbolTable& st_ref,
                                            std::size_t from, bool final_pass) {
    const IfConstexprPass pass(final_pass, false);
    // #2943 — first the `noexcept(e)` operators the patterns left: an
    // `if constexpr (noexcept(T()))` is decided on their value, and
    // every site that completes an instance tree (the pipeline's
    // instance passes, the late instantiation in lowering) runs this.
    fold_noexcept_operator_in_instances(registry, st_ref, from, nullptr);
    evaluate_if_constexpr_in_instances(registry, st_ref, from);
}

bool settle_if_constexpr_of_undeduced_returns(InstanceRegistry& registry, SymbolTable& st, std::size_t from) {
    const struct InInstance {
        const bool saved = std::exchange(g_if_constexpr_in_instance, true);
        ~InInstance() { g_if_constexpr_in_instance = saved; }
    } in_instance;
    const IfConstexprPass last_pass(true, false);
    DiscardedStatements discarded(st);
    bool folded = false;
    for (std::size_t i = from; i < registry.entries().size(); ++i) {
        const auto& inst = registry.entries()[i];
        if (inst && !inst->pruned && inst->tree) folded |= settle_undeduced_functions(*inst->tree, st);
    }
    return folded;
}

static void evaluate_if_constexpr_in_instances(InstanceRegistry& registry, SymbolTable& st_ref, std::size_t from) {
    DiscardedStatements discarded(st_ref);
    for (std::size_t i = from; i < registry.entries().size(); ++i) {
        const auto& inst = registry.entries()[i];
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
        // #3152 — an instance is a templated entity: its discarded
        // statements are not instantiated ([stmt.if]/2).
        evaluate_if_constexpr_in(*inst, st_ref);
    }
}

// =============================================================================
// Phase N v2.5 — backend-aware NTTP folding.
//
// Lowers AST expressions to a small standalone ir::IrNode (no locals,
// no this-pointer) referencing functions already collected in the
// existing Module, then asks ConstantEvaluator::evaluate_expr for the value.
// Only handles the shapes that actually appear in NTTP cond context:
// literals, arithmetic, comparisons, logical, unary, and direct calls
// to free functions whose ir::Function is in `module`.
// =============================================================================

namespace {

// Guards the `constexpr` variable splice below against a resolution
// cycle (`resolved_decl` pointing back into the initializer we came
// from). Well-formed code never nests this deep.
constexpr int kMaxFoldDepth = 32;

ir::IrNodePtr lower_for_fold(const Node& expr, ir::Module& m, int depth = 0,
                             bool call_operand = false);

ir::Function* find_function_by_ast(ir::Module& m, const Node* fn_ast) {
    if (!fn_ast) return nullptr;
    for (const auto& f : m.functions) {
        if (f && f->ast_back == fn_ast) return f.get();
    }
    return nullptr;
}

// `f(…)`, `ns::f(…)`, `f<3>(…)`: the name the resolver binds to the function called.
bool names_a_callee(const Node& callee) {
    return callee.kind == NodeKind::NameRef || callee.kind == NodeKind::QualifiedName
        || callee.kind == NodeKind::TemplateId;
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

// #2208: prove top-level volatile through pinned aliases only. A pointer
// stops the walk: volatile on its pointee does not qualify the object.
bool volatile_object_type(const Node* type) {
    for (int depth = 0; type && depth < kMaxFoldDepth; ++depth) {
        if (type->is_dependent) return false;
        if (type->kind == NodeKind::QualifiedType) {
            if (type->keyword_id == KeywordId::Volatile) return true;
            type = type->children.empty() ? nullptr : type->children[0].get();
            continue;
        }
        const Node* next = value_category::alias_hop_through_pin(type);
        if (!next) return false;
        type = next;
    }
    return false;
}

const Node* named_builtin_object_type(const Node& name) {
    const Declaration* d = name.resolved_decl;
    if (!d && name.kind == NodeKind::QualifiedName && !name.children.empty()
        && name.children.back()) d = name.children.back()->resolved_decl;
    if (!d || d->kind != DeclKind::Variable || !d->ast_node
        || d->ast_node->kind != NodeKind::VarDecl
        || d->ast_node->children.empty() || !d->ast_node->children[0])
        return nullptr;
    const Node* type = d->ast_node->children[0].get();
    const Node* builtin = nttp_param_builtin(*type);
    return builtin && builtin->keyword_id != KeywordId::Auto ? type : nullptr;
}

// Before overload resolution, a missing operator pin does not establish
// builtin semantics. Prove primitive operands before treating an operator
// as a read: operator+(const volatile int&, C) need not read its reference.
bool builtin_value_operand(const Node& expr, int depth = 0) {
    if (depth >= kMaxFoldDepth || expr.is_dependent || !expr.ud_suffix.empty())
        return false;
    if (is_template_arg_literal(expr)) return true;
    if (expr.kind == NodeKind::NameRef || expr.kind == NodeKind::QualifiedName)
        return named_builtin_object_type(expr) != nullptr;
    if (expr.kind == NodeKind::SizeofExpr || expr.kind == NodeKind::SizeofType)
        return true;
    if (expr.kind == NodeKind::ParenExpr || expr.kind == NodeKind::BinaryOp
        || expr.kind == NodeKind::TernaryExpr
        || (expr.kind == NodeKind::UnaryOp
            && (expr.punct_id == PunctuatorId::Plus
                || expr.punct_id == PunctuatorId::Minus
                || expr.punct_id == PunctuatorId::Tilde
                || expr.punct_id == PunctuatorId::LogicalNot))) {
        if (expr.children.empty()) return false;
        for (const auto& child : expr.children)
            if (!child || !builtin_value_operand(*child, depth + 1)) return false;
        return true;
    }
    return false;
}

// The initializer of the constant variable a name refers to, or null
// when the name is anything else (a mutable variable, a parameter, a
// type, an unresolved name). Qualified spellings (`S::m`) may pin the
// declaration on the QualifiedName itself or on its trailing NameRef.
// Accepts both `constexpr` and a plain `const` OBJECT — [expr.const]
// makes `const int c = 10;` a usable constant expression too, and the
// top-level-QualifiedType test keeps pointers and references out.
const Node* constant_var_initializer(const Node& name) {
    const Declaration* d = constant_name_decl(name);
    if (!d || d->kind != DeclKind::Variable) return nullptr;
    const Node* var = d->ast_node;
    if (!var || var->kind != NodeKind::VarDecl || var->children.size() < 3) {
        return nullptr;
    }
    const Node* type = var->children[0].get();
    if (volatile_object_type(type)) return nullptr;
    const bool const_object = type && type->kind == NodeKind::QualifiedType
                              && value_category::is_const_qualified_type(type);
    if (!d->is_constexpr && !const_object) return nullptr;
    // The default initializer of a non-static member is not the value every object has.
    if (!d->is_static_member && d->owning_scope && d->owning_scope->kind == ScopeKind::Class) return nullptr;
    return var->children[2].get();
}

// The initializer of a constant declared `auto` and no more, whose type is that
// of the initializer ([dcl.type.auto.deduct]); through other such constants and
// parentheses. Null for a braced list, and where `name` is anything else.
const Node* auto_constant_initializer(const Node& name) {
    const Node* cur = &name;
    const Node* found = nullptr;
    for (int hop = 0; hop < kMaxNameFoldDepth; ++hop) {
        while (cur->kind == NodeKind::ParenExpr && cur->children.size() == 1 && cur->children[0])
            cur = cur->children[0].get();
        if (hop > 0) found = cur;
        if (cur->kind != NodeKind::NameRef && cur->kind != NodeKind::QualifiedName) return found;
        const Node* const init = constant_var_initializer(*cur);
        if (!init || init->kind == NodeKind::InitList) return found;
        const Node* type = constant_name_decl(*cur)->ast_node->children[0].get();
        while (type && type->kind == NodeKind::QualifiedType && !type->children.empty()) type = type->children[0].get();
        if (!type || !ast_helpers::is_auto_builtin(*type)) return found;
        cur = init;
    }
    return nullptr;
}

// The function (or the lambda) that the constant pointer `name` points to, as its initializer names it.
const Node* constant_function_pointer(const Node& name) {
    if (name.kind != NodeKind::NameRef && name.kind != NodeKind::QualifiedName) return nullptr;
    const Node* init = constant_var_initializer(name);
    while (init && init->children.size() == 1 && init->children[0]
           && (init->kind == NodeKind::ParenExpr || init->kind == NodeKind::InitList
               || (init->kind == NodeKind::UnaryOp && init->punct_id == PunctuatorId::Amp))) init = init->children[0].get();
    if (const Node* const closure = init ? auto_constant_initializer(*init) : nullptr) init = closure;
    if (!init || init->kind == NodeKind::LambdaExpr) return init;
    const Declaration* const d = init->kind == NodeKind::NameRef || init->kind == NodeKind::QualifiedName
        ? constant_name_decl(*init) : nullptr;
    return d && d->kind == DeclKind::Function ? init : nullptr;
}

// #1840 — an operator expression pinned to an operator FUNCTION is a
// call of it ([over.match.oper]/2), lowered as one: a non-member
// constexpr / consteval function taking the operands one for one. Any
// other pin (a member operator, a rewritten candidate) does not fold;
// the built-in IR operator would compute what the program does not.
ir::IrNodePtr lower_pinned_operator_for_fold(const Node& expr, ir::Module& m, int depth) {
    if (expr.kind == NodeKind::PostfixUnaryOp) return nullptr;
    const Declaration* d = provable_user_operator(expr, nullptr, 0);
    std::vector<const Node*> params;
    if (!d || !operator_params(*d, expr.children.size(), params)) return nullptr;
    // An operand is a prvalue: a reference parameter would need a
    // materialised temporary this lowering does not build.
    for (const Node* p : params)
        if (!p || p->kind == NodeKind::ReferenceType) return nullptr;
    ir::Function* target = find_function_by_ast(m, d->ast_node);
    if (!target || (!target->is_constexpr && !target->is_consteval)) return nullptr;
    auto n = std::make_unique<ir::IrNode>();
    n->kind = ir::IrKind::Call;
    n->callee = target;
    n->type = target->return_type;
    n->start_loc = expr.start_loc;
    for (const auto& a : expr.children) {
        if (!a) return nullptr;
        auto arg_ir = lower_for_fold(*a, m, depth, true);
        if (!arg_ir) return nullptr;
        n->children.push_back(std::move(arg_ir));
    }
    return n;
}

// #1636 — an operand the arms of `lower_for_fold` do not lower (an
// enumerator, a character literal, `sizeof`, a cast, a conditional, a
// comma) that the ONE integral folder evaluates: its value as a
// constant, in the type the folder gives it (promoted, as it carries
// every value; an argument is converted to its parameter's type when the
// callee binds it). Anything the folder cannot evaluate stays unlowered.
ir::IrNodePtr folded_constant_for_fold(const Node& expr, ir::Module& m) {
    EvalCtx ctx(m.target.info);
    ctx.leg = EnumLeg::Any;
    const FoldedValue v = eval(expr, 0, ctx);
    auto n = std::make_unique<ir::IrNode>();
    n->start_loc = expr.start_loc;
    if (v.kind == FoldedValue::Int) {
        n->kind = ir::IrKind::IntConst;
        n->int_value = v.int_val;
        n->type = m.types.int_t(v.ity);
        return n;
    }
    if (v.kind == FoldedValue::Bool) {
        n->kind = ir::IrKind::BoolConst;
        n->bool_value = v.bool_val;
        n->type = m.types.bool_t();
        return n;
    }
    return nullptr;
}

// `"abc"`, the argument number `index` of a call of `target`, whose parameter there is a `const char*`.
ir::IrNodePtr string_literal_for_fold(const Node& literal, const ir::Function& target, std::size_t index) {
    const ir::TypePtr type = index < target.params.size() && target.params[index] ? target.params[index]->type : nullptr;
    if (!is_plain_string_literal(literal) || !type || type->kind != ir::TypeKind::Pointer || !type->pointee
        || type->pointee->kind != ir::TypeKind::Int || type->pointee->int_.kind != IntKind::Char) return nullptr;
    auto n = std::make_unique<ir::IrNode>();
    n->kind = ir::IrKind::StringConst;
    n->text = literal.text;
    n->field_index = 8;
    n->type = type;
    n->start_loc = literal.start_loc;
    return n;
}

// `&x` of a variable with static storage, an argument of a call: `less(&x, &y)`.
ir::IrNodePtr address_of_variable_for_fold(const Node& name, ir::Module& m) {
    const Declaration* d = name.resolved_decl;
    if (!d && name.kind == NodeKind::QualifiedName && !name.children.empty() && name.children.back())
        d = name.children.back()->resolved_decl;
    if (!d || d->kind != DeclKind::Variable || !d->ast_node) return nullptr;
    for (const auto& g : m.globals) {
        if (!g || g->ast_back != d->ast_node || !g->type || g->type->kind == ir::TypeKind::Reference) continue;
        auto global = std::make_unique<ir::IrNode>();
        global->kind = ir::IrKind::GlobalRef;
        global->global_ref = g.get();
        global->type = g->type;
        global->start_loc = name.start_loc;
        auto address = std::make_unique<ir::IrNode>();
        address->kind = ir::IrKind::UnaryOp;
        address->un_op = ir::UnOp::AddrOf;
        address->type = m.types.pointer_to(g->type);
        address->start_loc = name.start_loc;
        address->children.push_back(std::move(global));
        return address;
    }
    return nullptr;
}

ir::IrNodePtr lower_for_fold(const Node& expr, ir::Module& m, int depth,
                             bool call_operand) {
    switch (expr.kind) {
        case NodeKind::IntegerLit: {
            // [lex.icon]/3 — the ONE literal-typing rule, on the module's
            // target; a user-defined literal is a call, not folded here.
            const std::optional<IntKind> k =
                integer_literal_kind_of(expr, m.target.info);
            if (!k) return nullptr;
            auto n = std::make_unique<ir::IrNode>();
            n->kind = ir::IrKind::IntConst;
            n->int_value = expr.int_value;
            n->type = m.types.int_t(*k);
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
        case NodeKind::FloatLit: {   // `half(3) > 1.5`
            const std::optional<target::FloatKind> k = floating_literal_kind_of(expr, m.target.info);
            if (!k) return nullptr;
            auto n = std::make_unique<ir::IrNode>();
            n->kind = ir::IrKind::FloatConst;
            n->float_value = expr.float_value;
            n->text = expr.float_spelling();
            n->type = m.types.float_t(*k);
            n->start_loc = expr.start_loc;
            return n;
        }
        case NodeKind::ParenExpr:
            return expr.children.empty()
                       ? nullptr
                       : lower_for_fold(*expr.children[0], m, depth, call_operand);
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
            // #1636 — an ENUMERATOR (`t(A)` for `enum S { A = 2 }`) is a
            // constant of its enumeration, read by the ONE enumerator fold.
            if (enumerator_decl(expr))
                return call_operand ? folded_constant_for_fold(expr, m) : nullptr;
            const Node* init = constant_var_initializer(expr);
            if (!init) return nullptr;
            return lower_for_fold(*init, m, depth + 1, call_operand);
        }
        case NodeKind::BinaryOp: {
            if (expr.children.size() != 2) return nullptr;
            if (auto call = lower_pinned_operator_for_fold(expr, m, depth)) return call;
            ir::BinOp op;
            if (!map_bin_op(expr.punct_id, op)) return nullptr;
            auto l = lower_for_fold(*expr.children[0], m, depth, call_operand);
            auto r = lower_for_fold(*expr.children[1], m, depth, call_operand);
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
            if (auto call = lower_pinned_operator_for_fold(expr, m, depth)) return call;
            if (call_operand && expr.kind == NodeKind::UnaryOp && expr.punct_id == PunctuatorId::Amp)
                return address_of_variable_for_fold(*expr.children[0], m);
            ir::UnOp op;
            if (!map_un_op(expr.punct_id,
                            expr.kind == NodeKind::PostfixUnaryOp, op)) {
                return nullptr;
            }
            auto operand = lower_for_fold(*expr.children[0], m, depth, call_operand);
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
            if (!names_a_callee(callee)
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
            // A call written directly as the argument, `Buf<f()>`, folds
            // unless that is proven of its callee.
            if (target->never_constant || (depth > 0 && !target->is_constexpr && !target->is_consteval)) {
                return nullptr;
            }
            auto n = std::make_unique<ir::IrNode>();
            n->kind = ir::IrKind::Call;
            n->callee = target;
            n->type = target->return_type;
            n->start_loc = expr.start_loc;
            const Node& args = *expr.children[1];
            if (args.kind != NodeKind::ArgList) return nullptr;
            if (target->owning_class && !target->params.empty() && target->params[0]
                && target->params[0]->name == "this") {
                // `l(41)`: the call operator takes the object first. A closure without captures
                // does not read it.
                if (!is_call_operator_of_a_stateless_closure(*callee.resolved_decl)) return nullptr;
                auto object = std::make_unique<ir::IrNode>();
                object->kind = ir::IrKind::NullPtrConst;
                object->type = target->params[0]->type;
                object->start_loc = expr.start_loc;
                n->children.push_back(std::move(object));
            }
            for (const auto& a : args.children) {
                if (!a) continue;
                auto arg_ir = lower_for_fold(*a, m, depth, true);
                if (!arg_ir) arg_ir = string_literal_for_fold(*ast_helpers::peel_parens(a.get()), *target, n->children.size());
                if (!arg_ir) return nullptr;
                n->children.push_back(std::move(arg_ir));
            }
            return n;
        }
        default:
            // Only a call's operand: a template argument itself keeps the
            // spelling the key leg gives it (`ebox<E(1)>`, `X<E::a>` keep
            // their enumeration type, #1040 / #3143).
            return call_operand ? folded_constant_for_fold(expr, m) : nullptr;
    }
}

NodePtr value_to_literal(const ir::Value& v, const Node& src, const target::TargetInfo& ti,
                         ir::TypePtr type) {
    // #2300 T5 — an integer register value is a `Wide`; a literal
    // carries the low 64 bits, the widest a literal's `int_value` holds.
    if (auto* i = ir::get_if<ir::Wide>(&v.payload)) {
        // #1636 — in the type the evaluated expression HAS (the callee's
        // return type): `twice(0x100000000L)` of a `consteval long` is a
        // `long`, never the `int` it was narrowed to (0). An enumeration
        // result keeps the old `int` literal.
        IntKind k = IntKind::Int;
        if (type && type->kind == ir::TypeKind::Int && !type->enum_of)
            k = type->int_.kind;
        // #3248 — an enumeration result keeps that `int` literal only
        // while `int` holds its value: `enum class SC : long long { P =
        // 1LL << 40 }` returned by a consteval function was folded to
        // the `int` 0. A value outside `int` takes the enumeration's
        // underlying type, which holds every value of the enumeration
        // ([dcl.enum]/8); the fold's caller restores the enumeration
        // type itself around the literal.
        if (type && type->kind == ir::TypeKind::Int && type->enum_of) {
            const std::int64_t v = i->low_i64();
            const unsigned bits = ti.int_rep(IntKind::Int).width_bits;
            const std::int64_t lo = -(std::int64_t{1} << (bits - 1));
            const std::int64_t hi = (std::int64_t{1} << (bits - 1)) - 1;
            if (v < lo || v > hi) k = type->int_.kind;
        }
        return make_int_lit(ti, i->low_i64(), src, k);
    }
    if (auto* b = ir::get_if<bool>(&v.payload)) {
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
// The only shape claimed is a call, written as the argument or reached
// THROUGH the initializer of the constant object the argument names
// (`depth > 0`), to a function that exists as a concrete `ir::Function`
// and is not constexpr, as `lower_for_fold` asks. Everything else —
// dependent args, unresolved callees, function templates with no
// lowered instance — stays silent, per the house rule that a validator
// fires only on provably-pinned shapes.
std::size_t certain_operands(const Node& expr) {
    const bool logical = expr.kind == NodeKind::BinaryOp
        && (expr.punct_id == PunctuatorId::LogicalAnd || expr.punct_id == PunctuatorId::LogicalOr);
    return (logical || expr.kind == NodeKind::TernaryExpr) && !expr.children.empty() ? 1 : expr.children.size();
}

const Node* non_constant_call_in(const Node& expr, ir::Module& m, int depth) {
    if (depth >= kMaxFoldDepth) return nullptr;
    // Evaluates none of the calls inside it: an unevaluated operand
    // (`decltype(x)`, a type argument), a lambda's body.
    if (expr.kind == NodeKind::DecltypeExpr || expr.kind == NodeKind::SizeofExpr
        || expr.kind == NodeKind::NoexceptExpr || expr.kind == NodeKind::LambdaExpr)
        return nullptr;
    if (expr.kind == NodeKind::CallExpr && !expr.children.empty()) {
        const Node& callee = *expr.children[0];
        if ((callee.kind == NodeKind::NameRef
             || callee.kind == NodeKind::QualifiedName)
            && callee.resolved_decl && callee.resolved_decl->ast_node) {
            ir::Function* target =
                find_function_by_ast(m, callee.resolved_decl->ast_node);
            if (target && (target->never_constant
                           || (depth > 0 && !target->is_constexpr && !target->is_consteval))) {
                return &expr;
            }
        }
    }
    if (expr.kind == NodeKind::NameRef || expr.kind == NodeKind::QualifiedName) {
        const Node* init = constant_var_initializer(expr);
        return init ? non_constant_call_in(*init, m, depth + 1) : nullptr;
    }
    for (std::size_t i = 0; i < certain_operands(expr); ++i) {
        if (!expr.children[i]) continue;
        if (const Node* bad = non_constant_call_in(*expr.children[i], m, depth)) return bad;
    }
    return nullptr;
}

// A one-sided proof of an evaluated volatile lvalue-to-rvalue conversion.
// Only scalar value contexts recurse. In particular, sizeof/decltype,
// address-taking, reference binding and unknown call signatures do not.
const Node* volatile_read_in(const Node& expr, const target::TargetInfo& ti, int depth = 0) {
    if (depth >= kMaxFoldDepth || expr.is_dependent) return nullptr;
    if (expr.resolved_decl && expr.resolved_decl->kind == DeclKind::Function)
        return nullptr;
    if (expr.kind == NodeKind::NameRef || expr.kind == NodeKind::QualifiedName) {
        const Node* type = named_builtin_object_type(expr);
        if (!type) return nullptr;
        if (volatile_object_type(type)) return &expr;
        const Node* init = constant_var_initializer(expr);
        return init ? volatile_read_in(*init, ti, depth + 1) : nullptr;
    }
    if (expr.kind == NodeKind::ParenExpr && expr.children.size() == 1)
        return volatile_read_in(*expr.children[0], ti, depth + 1);
    if (expr.kind == NodeKind::UnaryOp && expr.children.size() == 1) {
        if (!builtin_value_operand(expr)) return nullptr;
        if (expr.punct_id == PunctuatorId::Plus
            || expr.punct_id == PunctuatorId::Minus
            || expr.punct_id == PunctuatorId::Tilde
            || expr.punct_id == PunctuatorId::LogicalNot)
            return volatile_read_in(*expr.children[0], ti, depth + 1);
        return nullptr;
    }
    if (expr.kind == NodeKind::BinaryOp && expr.children.size() == 2) {
        if (!builtin_value_operand(expr)) return nullptr;
        if (const Node* bad = volatile_read_in(*expr.children[0], ti, depth + 1))
            return bad;
        if (expr.punct_id == PunctuatorId::LogicalAnd
            || expr.punct_id == PunctuatorId::LogicalOr) {
            const auto lhs = nttp_value(*expr.children[0], ti);
            if (!lhs || (expr.punct_id == PunctuatorId::LogicalAnd && !*lhs)
                || (expr.punct_id == PunctuatorId::LogicalOr && *lhs))
                return nullptr;
        }
        return volatile_read_in(*expr.children[1], ti, depth + 1);
    }
    if (expr.kind == NodeKind::TernaryExpr && expr.children.size() == 3) {
        if (!builtin_value_operand(expr)) return nullptr;
        if (const Node* bad = volatile_read_in(*expr.children[0], ti, depth + 1))
            return bad;
        const auto condition = nttp_value(*expr.children[0], ti);
        return condition ? volatile_read_in(
            *expr.children[*condition ? 1 : 2], ti, depth + 1) : nullptr;
    }
    return nullptr;
}

void validate_volatile_nttp_args(const Node& tid, Diagnostics& diag, const target::TargetInfo& ti) {
    if (tid.kind != NodeKind::TemplateId || tid.children.size() != 2
        || !tid.children[0] || !tid.children[1]
        || tid.children[1]->kind != NodeKind::TemplateArgList) return;
    const Node& head = *tid.children[0];
    const Declaration* d = head.resolved_decl;
    if (!d && head.kind == NodeKind::QualifiedName && !head.children.empty()
        && head.children.back()) d = head.children.back()->resolved_decl;
    if (!d || !d->template_decl_node) return;
    const Node& td = *d->template_decl_node;
    if (td.kind != NodeKind::TemplateDecl || td.children.empty()
        || !td.children[0] || td.children[0]->kind != NodeKind::TemplateParamList)
        return;
    const Node& params = *td.children[0];
    const Node& args = *tid.children[1];
    const std::size_t count = std::min(params.children.size(), args.children.size());
    for (std::size_t i = 0; i < count; ++i) {
        const Node* param = params.children[i].get();
        if (!param || param->is_pack) break;
        if (param->kind != NodeKind::TemplateNonTypeParam
            || param->children.empty() || !param->children[0] || !args.children[i])
            continue;
        // Fixed integral/enum value parameters and plain auto require a
        // value. decltype(auto) may instead deduce an object reference.
        const Node* type = nttp_param_builtin(*param->children[0]);
        if (nttp_identity_of_param(*param) != NttpIdentity::Value
            && !(type && type->keyword_id == KeywordId::Auto)) continue;
        if (const Node* bad = volatile_read_in(*args.children[i], ti)) {
            diag.error(loc_of_node(*bad),
                "template argument is not a constant expression:"
                " read of a volatile-qualified object");
        }
    }
}

std::string builtin_spelling(KeywordId kw, std::uint8_t mods) {
    std::string s;
    if (mods & kTypeModUnsigned) s += "unsigned ";
    if (mods & kTypeModShort) s += "short ";
    if (mods & kTypeModLongLong) s += "long long ";
    else if (mods & kTypeModLong) s += "long ";
    const std::string_view k = keyword_spelling(kw);
    s.append(k.data(), k.size());
    return s;
}

// `why`: what in the evaluation is not constant ([expr.const]/5).
NodePtr try_fold_via_backend(const Node& expr, ir::Module& m,
                               ir::ConstantEvaluator& backend, Diagnostics& /*diag*/,
                               std::string* why = nullptr) {
    auto ir_expr = lower_for_fold(expr, m);
    if (!ir_expr) return nullptr;
    try {
        ir::Value v = backend.evaluate_expr(*ir_expr);
        return value_to_literal(v, expr, m.target.info, ir_expr->type);
    } catch (const std::exception& error) {
        if (why) *why = ir::not_a_constant(error.what());
        // Evaluation hit a Placeholder, undefined function, etc.
        // Leave the arg unfolded — caller falls back to the original
        // (broken) instance path which surfaces the eventual error.
        return nullptr;
    }
}

// The constant expressions that nothing evaluates here, or something later: a case label, the
// width of a bit-field, an enumerator, the condition of a noexcept- or explicit-specifier.
class DeclaredConstants {
public:
    DeclaredConstants(ir::Module& module, ir::ConstantEvaluator& backend, Diagnostics& diag)
        : module_(module), backend_(backend), diag_(diag) {}

    void check(const Node& n) {
        if (n.kind == NodeKind::TemplateDecl && !n.children.empty() && n.children[0] && !n.children[0]->children.empty())
            return;
        if (n.kind == NodeKind::CaseLabel) { constant(n, 0, "a case label"); constant(n, 1, "a case label"); }
        if (n.kind == NodeKind::BitFieldDecl) constant(n, 2, "the width of a bit-field");
        if (n.kind == NodeKind::Enumerator) constant(n, 1, "the value of an enumerator");
        if (n.kind == NodeKind::EnumDecl)
            for (std::size_t i = 0; i < n.children.size(); ++i)
                if (const Node* const e = n.children[i].get(); e && e->kind == NodeKind::Enumerator && e->children.size() > 1)
                    names_declared_before(*e->children[1], n, i);
        if (n.kind == NodeKind::NoexceptSpec) constant(n, 0, "the condition of a noexcept-specifier");
        if (n.kind == NodeKind::DeclModifierList)
            for (std::size_t i = 1; i < n.children.size(); ++i)
                if (n.children[i] && n.children[i]->kind == NodeKind::ParenExpr && n.children[i - 1]
                    && n.children[i - 1]->keyword_id == KeywordId::Explicit)
                    constant(n, i, "the condition of an explicit-specifier");
        // `(TokenKw alignas) (8)` or `(TokenKw alignas (8))`
        for (std::size_t i = 0; i < n.children.size(); ++i) {
            const Node* const kw = n.children[i].get();
            if (!kw || kw->kind != NodeKind::TokenKw || kw->keyword_id != KeywordId::Alignas) continue;
            if (kw->children.empty()) constant(n, i + 1, "the operand of 'alignas'");
            else constant(*kw, 0, "the operand of 'alignas'");
        }
        for (const auto& c : n.children)
            if (c) check(*c);
    }

private:
    ir::Module& module_;
    ir::ConstantEvaluator& backend_;
    Diagnostics& diag_;
    ir::Doubtful doubtful_;

    // An enumerator is declared behind its value ([basic.scope.pdecl]/4): `e`, in the value of the enumerator `at` of
    // `list`, names none of the later ones.
    void names_declared_before(const Node& e, const Node& list, std::size_t at) {
        for (std::size_t i = at; e.kind == NodeKind::NameRef && e.resolved_decl && i < list.children.size(); ++i)
            if (list.children[i] && list.children[i].get() == e.resolved_decl->ast_node && !diag_.has_error_at(loc_of_node(e)))
                diag_.error(loc_of_node(e), "'" + std::string(e.text) + "' is not declared yet: its enumerator comes later");
        for (const auto& c : e.children)
            if (c) names_declared_before(*c, list, at);
    }

    void constant(const Node& n, std::size_t i, const char* what) {
        const Node* const e = ast_helpers::child_at(n, i);
        if (!e || diag_.has_error_at(loc_of_node(*e))) return;
        std::string why;
        if (non_constant_call_in(*e, module_, 0)) why = "it calls a function that is not 'constexpr'";
        else if (calls_a_doubtful_function(*e)) (void)try_fold_via_backend(*e, module_, backend_, diag_, &why);
        if (!why.empty()) diag_.error(loc_of_node(*e), std::string(what) + " is not a constant expression: " + why);
    }

    bool calls_a_doubtful_function(const Node& e) {
        if (e.kind == NodeKind::CallExpr && !e.children.empty() && e.children[0] && e.children[0]->resolved_decl)
            if (const ir::Function* f = find_function_by_ast(module_, e.children[0]->resolved_decl->ast_node))
                if (doubtful_(*f)) return true;
        for (const auto& c : e.children)
            if (c && calls_a_doubtful_function(*c)) return true;
        return false;
    }
};

}  // namespace

bool argument_awaits_the_backend(const Node& arg, const Node& type, SymbolTable& st) {
    const Node* const builtin = nttp_param_builtin(type);
    if ((builtin ? is_floating_nttp_type(*builtin, st.target_info()) : !enum_decl_of_type(&type))
        || is_template_arg_literal(arg)) return false;
    const std::function<bool(const Node&, int)> over_a_call = [&](const Node& e, int hops) {
        if (e.kind == NodeKind::DecltypeExpr || e.kind == NodeKind::SizeofExpr || e.kind == NodeKind::LambdaExpr) return false;
        if (e.kind == NodeKind::CallExpr && !e.children.empty() && e.children[0] && names_a_callee(*e.children[0])
            && !nttp_param_builtin(*e.children[0]) && !enum_decl_of_type(e.children[0].get())) return true;
        if (e.kind == NodeKind::NameRef || e.kind == NodeKind::QualifiedName) {
            const Node* const init = hops < kMaxFoldDepth ? constant_var_initializer(e) : nullptr;
            return init && over_a_call(*init, hops + 1);
        }
        return std::any_of(e.children.begin(), e.children.end(), [&](const NodePtr& c) { return c && over_a_call(*c, hops); });
    };
    return over_a_call(arg, 0) && !fold_template_arg(arg, st) && !is_enumeration_value(arg, st.target_info());
}

bool compute_calls_left_to_the_backend(ir::Module& module, ir::ConstantEvaluator& backend) {
    bool any = false;
    for (auto& [key, call] : calls_of_the_backend()) {
        if (call.value) continue;
        ir::Function* const target = find_function_by_ast(module, call.function);
        if (!target || target->params.size() != call.args.size()) continue;   // later, or never
        call.value.emplace();
        any = true;
        if (target->never_constant || (!target->is_constexpr && !target->is_consteval)) continue;
        ir::IrNode run;
        run.kind = ir::IrKind::Call;
        run.callee = target;
        run.type = target->return_type;
        bool lowered = true;
        for (const auto& [a, text] : call.args) {
            if (text) {
                run.children.push_back(string_literal_for_fold(*text, *target, run.children.size()));
                lowered = lowered && run.children.back();
                continue;
            }
            auto arg = std::make_unique<ir::IrNode>();
            const bool truth = a.kind == FoldedValue::Bool;
            arg->kind = truth ? ir::IrKind::BoolConst : ir::IrKind::IntConst;
            arg->int_value = a.int_val;
            arg->bool_value = a.bool_val;
            arg->type = truth ? module.types.bool_t() : module.types.int_t(a.ity);
            run.children.push_back(std::move(arg));
        }
        if (!lowered) continue;
        try {
            const ir::Value v = backend.evaluate_expr(run);
            if (const NodePtr literal = value_to_literal(v, *call.function, module.target.info, run.type))
                *call.value = eval(*literal, 0, EvalCtx(module.target.info));
        } catch (const std::exception&) {   // no constant
        }
    }
    return any;
}

void validate_constants_of_declarations(const Node& root, ir::Module& module, ir::ConstantEvaluator& backend,
                                        Diagnostics& diag) {
    DeclaredConstants(module, backend, diag).check(root);
}

bool is_implicitly_constexpr(const Node& function) {
    const Node* const params = ast_helpers::child_at(function, 2);
    const Node* const last = params && params->kind == NodeKind::ParamList && !params->children.empty()
        ? params->children.back().get() : nullptr;
    const Node* const name = last ? ast_helpers::child_at(*last, 1) : nullptr;
    return name && name->text == "__rhs";
}

bool is_not_constexpr(const Declaration& d) {
    const Scope* const s = d.owning_scope;
    const bool closure = s && s->kind == ScopeKind::Class && s->owning_decl
        && s->owning_decl->name.substr(0, 9) == "__lambda_";
    return d.kind == DeclKind::Function && !d.is_constexpr && !d.is_consteval && !closure
        && !(d.ast_node && is_implicitly_constexpr(*d.ast_node));
}

bool is_run_time_variable(const Node& var) {
    const Node* t = var.kind == NodeKind::VarDecl ? ast_helpers::child_at(var, 0) : nullptr;
    bool is_const = false;
    for (int hop = 0; t && hop < 64; ++hop) {
        if (t->kind == NodeKind::QualifiedType) {
            if (t->keyword_id == KeywordId::Volatile) return true;
            is_const = is_const || t->keyword_id == KeywordId::Const;
            t = ast_helpers::child_at(*t, 0);
            continue;
        }
        const Declaration* d = t->resolved_decl;
        for (const Node* n = t; !d && n && (n->kind == NodeKind::QualifiedName || n->kind == NodeKind::TemplateId)
             && !n->children.empty();) {
            n = n->kind == NodeKind::QualifiedName ? n->children.back().get() : n->children[0].get();
            if (n) d = n->resolved_decl;
        }
        if (!d || !d->ast_node) break;
        const Node* const target = ast_helpers::alias_target_of(*d->ast_node);
        if (!target) {
            const Node* const def = d->ast_node->kind == NodeKind::TemplateDecl && !d->ast_node->children.empty()
                ? d->ast_node->children.back().get() : d->ast_node.get();
            return def && (def->kind == NodeKind::ClassDecl || (def->kind == NodeKind::EnumDecl && !is_const));
        }
        t = target;
    }
    if (!t) return false;
    if (t->kind == NodeKind::PointerType || t->kind == NodeKind::ArrayType) return true;
    if (t->kind != NodeKind::BuiltinType) return false;
    return !is_const || t->keyword_id == KeywordId::Double || t->keyword_id == KeywordId::Float;
}

const Node* never_constant_in(const Node& expr) {
    if (expr.kind == NodeKind::DecltypeExpr || expr.kind == NodeKind::SizeofExpr || expr.kind == NodeKind::SizeofType
        || expr.kind == NodeKind::NoexceptExpr || expr.kind == NodeKind::LambdaExpr || expr.kind == NodeKind::RequiresExpr)
        return nullptr;
    if (expr.kind == NodeKind::CallExpr && !expr.children.empty() && expr.children[0]) {
        const Declaration* const d = expr.children[0]->resolved_decl;
        if (d && is_not_constexpr(*d) && !d->is_template && !d->is_specialization && !d->is_dependent && d->ast_node
            && (d->ast_node->kind == NodeKind::FuncDef || d->ast_node->kind == NodeKind::FuncDecl)) return &expr;
    }
    if (expr.kind == NodeKind::BinaryOp && expr.children.size() == 2
        && (expr.punct_id == PunctuatorId::Less || expr.punct_id == PunctuatorId::LessEqual
            || expr.punct_id == PunctuatorId::Greater || expr.punct_id == PunctuatorId::GreaterEqual)) {
        const auto variable = [](const Node* e) -> const Declaration* {
            e = ast_helpers::peel_parens(e);
            if (!e || e->kind != NodeKind::UnaryOp || e->punct_id != PunctuatorId::Amp || e->children.size() != 1)
                return nullptr;
            const Declaration* const d = e->children[0]->resolved_decl;
            return d && d->kind == DeclKind::Variable && !d->is_dependent && d->ast_node
                    && d->ast_node->kind == NodeKind::VarDecl && !d->ast_node->children.empty() && d->ast_node->children[0]
                    && d->ast_node->children[0]->kind != NodeKind::ReferenceType ? d : nullptr;
        };
        const Declaration* const a = variable(expr.children[0].get());
        const Declaration* const b = variable(expr.children[1].get());
        if (a && b && a->ast_node != b->ast_node && a->name != b->name) return &expr;
    }
    for (std::size_t i = 0; i < certain_operands(expr); ++i)
        if (expr.children[i])
            if (const Node* found = never_constant_in(*expr.children[i])) return found;
    return nullptr;
}

void validate_template_arguments(const Node& n, SymbolTable& st, const Scope* scope, Diagnostics& diag, bool declared) {
    // Dependent bodies and substitution requirements own their diagnostics;
    // eagerly copied member ASTs are not evidence that a body is instantiated.
    if (n.kind == NodeKind::TemplateDecl || n.kind == NodeKind::RequiresExpr)
        return;
    if (const Scope* const own = st.scope_for(&n)) scope = own;
    if (const Node* const type = ambiguous_specialization_in(n, st, scope, declared); type && !diag.has_error_at(loc_of_node(*type)))
        diag.error(loc_of_node(*type), kAmbiguousSpecialization);
    declared = n.kind == NodeKind::DeclModifierList && std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& m) {
        return m && m->kind == NodeKind::TokenKw && (m->keyword_id == KeywordId::Extern
            || (m->keyword_id == KeywordId::Static && scope && scope->kind == ScopeKind::Class)); });
    if (n.kind == NodeKind::TemplateId) {
        validate_volatile_nttp_args(n, diag, st.target_info());
        // `Box<R*>` with `using R = int&;`
        if (n.children.size() > 1 && n.children[1] && n.children[1]->kind == NodeKind::TemplateArgList)
            for (const NodePtr& a : n.children[1]->children)
                if (a && (a->kind == NodeKind::PointerType || a->kind == NodeKind::ReferenceType || a->kind == NodeKind::ArrayType)
                    && !tree_has_dependent_name_ref(*a) && overload_internal::compound_type_cannot_be_formed(*a, st, scope)
                    && !diag.has_error_at(loc_of_node(*a))) {
                    std::string text;
                    diag.error(loc_of_node(*a), "the type " + (canonical::spell(*a, text, st.target_info()) ? "'" + text + "'" : "written here")
                                                    + " cannot be formed");
                }
        // Of a function template the candidates of the call are judged, by `rank_template_candidate`.
        if (class_constraints_fail(n, st, scope) && !diag.has_error_at(loc_of_node(n)))
            diag.error(loc_of_node(n), constraints_not_satisfied(n, st));
        NodePtr parameter;
        if (const Node* const a = unconverted_template_argument(n, st, scope, &parameter);
            a && !diag.has_error_at(loc_of_node(*a))) {
            const NodePtr of = infer_operand_type(*ast_helpers::peel_parens(a), st, scope, st.instance_registry());
            std::string from, to;
            if (of && canonical::spell(*of, from, st.target_info()) && canonical::spell(*parameter, to, st.target_info()))
                diag.error(loc_of_node(*a), "conversion from '" + from + "' to '" + to + "' in a converted constant expression");
        }
    }
    for (const auto& child : n.children) {
        if (child) validate_template_arguments(*child, st, scope, diag, declared);
    }
}

namespace {

// The constant expressions of the program that read a variable in front of its initializer: `extern const int n;`,
// `T<n + 1>`, and then `const int n = 3;` ([expr.const]/4: it is usable where its initializing declaration has been
// seen). One-sided: a read is a value of a builtin type that a builtin operation or a parameter by value takes. Bodies
// of templates are left out, for they are evaluated where they are instantiated.
class EarlyReads {
public:
    EarlyReads(SymbolTable& st, Diagnostics& diag, const Node& root) : st_(st), diag_(diag) { note_definitions(root); }

    void check(const Node& n, Scope* scope, bool in_function = false) {
        if (n.kind == NodeKind::RequiresExpr
            || (n.kind == NodeKind::TemplateDecl && !(n.children.size() > 1 && n.children[0] && n.children[0]->children.empty())))
            return;
        if (Scope* const own = st_.scope_for(&n)) scope = own;
        scope_ = scope;
        const bool generic = generic_;
        generic_ = generic_ || (n.kind == NodeKind::LambdaExpr && is_generic_lambda(n));
        const auto child = [&](std::size_t i) { return ast_helpers::child_at(n, i); };
        switch (n.kind) {
        case NodeKind::TemplateId: arguments(n); break;
        case NodeKind::StaticAssertDecl: case NodeKind::NoexceptSpec: value(child(0)); break;
        case NodeKind::CaseLabel: value(child(0)); value(child(1)); break;
        case NodeKind::BitFieldDecl: value(child(2)); break;
        case NodeKind::Enumerator: value(child(1)); break;
        case NodeKind::IfStmt: if (n.keyword_id == KeywordId::Constexpr) value(child(0)); break;
        // (In a function g++ and clang++ take `int a[n]` for an array of variable length.)
        case NodeKind::VarDecl: if (!in_function && child(0) && child(0)->kind == NodeKind::ArrayType) value(ast_helpers::child_at(*child(0), 1)); break;
        case NodeKind::TokenKw: if (n.keyword_id == KeywordId::Alignas) value(child(0)); break;
        case NodeKind::DeclModifierList: initializer(n); break;
        default: break;
        }
        const bool inside = in_function || n.kind == NodeKind::FuncDef || n.kind == NodeKind::CtorDef || n.kind == NodeKind::DtorDef
                            || n.kind == NodeKind::LambdaExpr;
        for (const auto& c : n.children)
            if (c) check(*c, scope, inside);
        generic_ = generic;
    }

private:
    SymbolTable& st_;
    Diagnostics& diag_;
    // By `g`: `int n::g(int k) { … }` and `friend int g(int k) { … }`, which no lookup finds.
    std::unordered_map<std::string_view, std::vector<const Node*>> elsewhere_;
    Scope* scope_ = nullptr;   // around the constant expression
    bool generic_ = false;     // in the body of a generic lambda

    void note_definitions(const Node& n, bool in_class = false) {
        if (n.kind == NodeKind::FuncDef) {
            const Node* const name = ast_helpers::child_at(n, 1);
            const Node* const leaf = name && name->kind == NodeKind::QualifiedName && !name->children.empty()
                ? name->children.back().get() : name;
            if (leaf && (leaf != name || in_class)) elsewhere_[leaf->text].push_back(&n);
            return;
        }
        for (const auto& c : n.children)
            if (c) note_definitions(*c, in_class || n.kind == NodeKind::ClassDecl);
    }

    void calls(const Node* e) {
        const Node* const call = e && !generic_ ? early_call(*e) : nullptr;
        if (call && !diag_.has_error_at(loc_of_node(*call)))
            diag_.error(loc_of_node(*call), "'" + std::string(function_name(*call->children[0])->text)
                                                + "' is called in a constant expression, and its definition comes later");
    }

    // `g`, `n::g`, `g<int>`
    static const Node* function_name(const Node& callee) {
        const Node* n = &callee;
        while (n && (n->kind == NodeKind::QualifiedName || n->kind == NodeKind::TemplateId) && !n->children.empty())
            n = n->kind == NodeKind::QualifiedName ? n->children.back().get() : n->children[0].get();
        return n && n->kind == NodeKind::NameRef ? n : nullptr;
    }

    // The call in what of `e` is evaluated for certain of a function that is only declared there: `constexpr int g(int);
    // constexpr int a = g(3); constexpr int g(int k) { return k; }` ([expr.const]/10).
    const Node* early_call(const Node& e) const {
        if (e.kind == NodeKind::DecltypeExpr || e.kind == NodeKind::SizeofExpr || e.kind == NodeKind::SizeofType
            || e.kind == NodeKind::NoexceptExpr || e.kind == NodeKind::LambdaExpr || e.kind == NodeKind::RequiresExpr
            || e.kind == NodeKind::TypeidExpr) return nullptr;
        if (e.kind == NodeKind::CallExpr && is_defined_later(e)) return &e;
        for (std::size_t i = 0; i < certain_operands(e); ++i)
            if (e.children[i])
                if (const Node* const found = early_call(*e.children[i])) return found;
        return nullptr;
    }

    // Are the functions that `call` can choose all declared in front of it and defined behind it, at namespace scope?
    bool is_defined_later(const Node& call) const {
        const Node* const args = ast_helpers::child_at(call, 1);
        const Node* path = ast_helpers::child_at(call, 0);
        if (path && path->kind == NodeKind::TemplateId) path = ast_helpers::child_at(*path, 0);
        if (!path || !args || !call.tu_order || !function_name(*path)) return false;
        LookupRequest req;
        req.from_scope = scope_;
        req.tu = call.tu_index;
        if (path->kind == NodeKind::QualifiedName) {
            req.global_qualified = path->is_global_qualified;
            for (const auto& c : path->children) {
                const bool last = c == path->children.back();
                if (!c || (c->kind != NodeKind::NameRef && !last)) return false;
                req.path.push_back(last ? function_name(*path)->text : c->text);
            }
        } else {
            req.path.push_back(path->text);
            // An argument of a class may bring other functions.
            for (const auto& a : args->children)
                if (!a || !has_builtin_type(*a, 0)) return false;
        }
        const LookupResult found = lookup_visible_at(st_, req, call.tu_order);
        bool declared = false, defined = false;
        for (const Declaration* const d : found.candidates) {
            const Node* const f = d ? d->ast_node.get() : nullptr;
            if (!f || d->kind != DeclKind::Function || !d->owning_scope || d->is_compiler_builtin || d->has_specialization
                || d->is_specialization || !f->tu_order || f->tu_index != call.tu_index
                || !(d->is_constexpr || d->is_consteval)) return false;
            if (f->tu_order > call.tu_order) defined = defined || f->kind == NodeKind::FuncDef;
            else if (f->kind == NodeKind::FuncDef) return false;
            else declared = true;
        }
        // (A definition in front of the call may be that of another function of this name.)
        if (const auto elsewhere = elsewhere_.find(function_name(*path)->text); elsewhere != elsewhere_.end())
            for (const Node* const f : elsewhere->second) {
                if (f->tu_order < call.tu_order || f->tu_index != call.tu_index) return false;
                defined = true;
            }
        return !found.is_ambiguous && declared && defined;
    }

    void value(const Node* e) {
        calls(e);
        const Node* const early = e ? read_in(*e, 0) : nullptr;
        if (!early || diag_.has_error_at(loc_of_node(*early))) return;
        diag_.error(loc_of_node(*early), "'" + std::string(constant_name_decl(*early)->name)
                                             + "' is read in a constant expression, and its initializer comes later");
    }

    void arguments(const Node& id) {
        const Node* const head = ast_helpers::child_at(id, 0);
        const Node* const args = ast_helpers::child_at(id, 1);
        if (args && args->kind == NodeKind::TemplateArgList)
            for (const auto& a : args->children) calls(a.get());
        const Declaration* const d = head ? constant_name_decl(*head) : nullptr;
        const Node* const td = d ? d->template_decl_node.get() : nullptr;
        const Node* const params = td && td->kind == NodeKind::TemplateDecl ? ast_helpers::child_at(*td, 0) : nullptr;
        if (!args || !params || args->kind != NodeKind::TemplateArgList) return;
        for (std::size_t i = 0; i < args->children.size() && i < params->children.size(); ++i) {
            const Node* const p = params->children[i].get();
            if (!p || p->is_pack) return;
            if (p->kind == NodeKind::TemplateNonTypeParam && !p->children.empty() && p->children[0] && is_builtin(*p->children[0]))
                value(args->children[i].get());
        }
    }

    // `constexpr int k = n;`, `constinit int k{n};`
    void initializer(const Node& list) {
        const auto has = [&](KeywordId k) {
            return std::any_of(list.children.begin(), list.children.end(), [&](const NodePtr& c) {
                return c && c->kind == NodeKind::TokenKw && c->keyword_id == k; });
        };
        const Node* const var = list.children.empty() ? nullptr : list.children.back().get();
        if (!var || var->kind != NodeKind::VarDecl || var->children.size() < 3 || !var->children[0] || !var->children[2]
            || !(has(KeywordId::Constexpr) || has(KeywordId::Constinit))) return;
        calls(var->children[2].get());
        if (!is_builtin(*var->children[0])) return;
        const Node* init = var->children[2].get();
        while ((init->kind == NodeKind::InitList || init->kind == NodeKind::ParenGroup || init->kind == NodeKind::ArgList)
               && init->children.size() == 1 && init->children[0]) init = init->children[0].get();
        value(init);
    }

    static bool is_builtin(const Node& type) { return nttp_param_builtin(type) != nullptr; }

    // The variable `name` whose initializer comes behind this use of it, null for any other.
    static const Node* later(const Node& name) {
        if ((name.kind != NodeKind::NameRef && name.kind != NodeKind::QualifiedName) || name.is_dependent) return nullptr;
        const Declaration* const d = constant_name_decl(name);
        const Node* const var = d && d->kind == DeclKind::Variable && !d->is_dependent ? d->ast_node.get() : nullptr;
        if (!var || var->kind != NodeKind::VarDecl || var->children.size() < 3 || !var->children[0] || !var->children[1] || !var->children[2]
            || !name.tu_order || var->tu_order <= name.tu_order || var->tu_index != name.tu_index) return nullptr;
        // The bodies of a class see all of its members, their initializers too ([class.mem.general]/7).
        const bool member = d->owning_scope && d->owning_scope->kind == ScopeKind::Class;
        return member && var->children[1]->kind != NodeKind::QualifiedName ? nullptr : var;
    }

    // Is `e` certainly of a builtin type? No operator is chosen for the operands yet.
    static bool has_builtin_type(const Node& e, int depth) {
        if (depth > kMaxFoldDepth || e.is_dependent) return false;
        const auto all = [&] {
            return std::all_of(e.children.begin(), e.children.end(), [&](const NodePtr& c) { return c && has_builtin_type(*c, depth + 1); });
        };
        switch (e.kind) {
        case NodeKind::NameRef: case NodeKind::QualifiedName: {
            const Declaration* const d = constant_name_decl(e);
            const Node* const var = d && d->kind == DeclKind::Variable ? d->ast_node.get() : nullptr;
            return var && var->kind == NodeKind::VarDecl && !var->children.empty() && var->children[0] && is_builtin(*var->children[0])
                && nttp_param_builtin(*var->children[0])->keyword_id != KeywordId::Auto;
        }
        case NodeKind::SizeofExpr: case NodeKind::SizeofType: return true;
        case NodeKind::BinaryOp: return e.punct_id != PunctuatorId::Comma && all();
        case NodeKind::ParenExpr: case NodeKind::UnaryOp: return !e.children.empty() && e.punct_id != PunctuatorId::Star && all();
        case NodeKind::CallExpr: {
            if (const Node* const type = ast_helpers::child_at(e, 0); type && type->kind == NodeKind::BuiltinType) return true;
            const Node* const f = called(e);
            return f && f->children[0] && is_builtin(*f->children[0]);
        }
        case NodeKind::SubscriptExpr: return element_of(e) != nullptr;
        default: return is_template_arg_literal(e);
        }
    }

    // The one function that `call` names, no template.
    static const Node* called(const Node& call) {
        const Node* const callee = ast_helpers::child_at(call, 0);
        const Declaration* const d = callee && (callee->kind == NodeKind::NameRef || callee->kind == NodeKind::QualifiedName)
            ? constant_function_decl(*callee) : nullptr;
        const Node* const f = d && !d->is_template && !d->is_dependent ? d->ast_node.get() : nullptr;
        return f && (f->kind == NodeKind::FuncDef || f->kind == NodeKind::FuncDecl) && f->children.size() > 2 && f->children[2]
                && f->children[2]->kind == NodeKind::ParamList ? f : nullptr;
    }

    static const Declaration* constant_function_decl(const Node& name) {
        const Declaration* const d = name.resolved_decl ? name.resolved_decl
            : name.kind == NodeKind::QualifiedName && name.children.back() ? name.children.back()->resolved_decl : nullptr;
        return d && d->kind == DeclKind::Function ? d : nullptr;
    }

    // The array whose element, of a builtin type, `a[i]` is.
    static const Node* element_of(const Node& e) {
        const Node* const a = ast_helpers::child_at(e, 0);
        const Declaration* const d = a && (a->kind == NodeKind::NameRef || a->kind == NodeKind::QualifiedName) ? constant_name_decl(*a) : nullptr;
        const Node* const type = d && d->kind == DeclKind::Variable && d->ast_node && d->ast_node->kind == NodeKind::VarDecl
            ? ast_helpers::peel_cv(ast_helpers::child_at(*d->ast_node, 0)) : nullptr;
        return type && type->kind == NodeKind::ArrayType && !type->children.empty() && type->children[0] && is_builtin(*type->children[0]) ? a : nullptr;
    }

    // The name in `e`, whose value is asked for, that is read too early.
    static const Node* read_in(const Node& e, int depth) {
        if (depth > kMaxFoldDepth || e.is_dependent) return nullptr;
        const auto in = [&](std::size_t i) { return e.children.size() > i && e.children[i] ? read_in(*e.children[i], depth + 1) : nullptr; };
        switch (e.kind) {
        case NodeKind::NameRef: case NodeKind::QualifiedName: return later(e) && has_builtin_type(e, depth) ? &e : nullptr;
        case NodeKind::ParenExpr: return e.children.size() == 1 ? in(0) : nullptr;
        case NodeKind::UnaryOp:
            return e.punct_id == PunctuatorId::Plus || e.punct_id == PunctuatorId::Minus || e.punct_id == PunctuatorId::Tilde
                    || e.punct_id == PunctuatorId::LogicalNot ? in(0) : nullptr;
        case NodeKind::BinaryOp:
            if (!has_builtin_type(e, depth)) return nullptr;
            if (const Node* const left = in(0)) return left;
            return certain_operands(e) > 1 ? in(1) : nullptr;
        case NodeKind::TernaryExpr: return in(0);
        case NodeKind::CastExpr: return e.children.size() == 2 && e.children[0] && is_builtin(*e.children[0]) ? in(1) : nullptr;
        case NodeKind::NamedCast:
            return e.keyword_id == KeywordId::StaticCast && e.children.size() == 2 && e.children[0] && is_builtin(*e.children[0]) ? in(1) : nullptr;
        case NodeKind::SubscriptExpr: {
            const Node* const a = element_of(e);
            return a && later(*a) ? a : a ? in(1) : nullptr;
        }
        case NodeKind::MemberAccess: {   // `s.v`, a value in the object
            const Node* const s = e.children.size() == 2 && e.punct_id == PunctuatorId::Dot ? e.children[0].get() : nullptr;
            const Node* const var = s && e.children[1] ? later(*s) : nullptr;
            const Declaration* const m = var ? plain_class_member(plain_class_of(var->children[0].get()), e.children[1]->text) : nullptr;
            return m && m->kind == DeclKind::Variable && !m->is_static_member && m->ast_node && m->ast_node->kind == NodeKind::VarDecl
                    && m->ast_node->children[0] && is_builtin(*m->ast_node->children[0]) ? s : nullptr;
        }
        case NodeKind::CallExpr: {
            const Node* const args = ast_helpers::child_at(e, 1);
            if (const Node* const type = ast_helpers::child_at(e, 0); type && type->kind == NodeKind::BuiltinType)   // `int(n)`
                return args && args->children.size() == 1 && args->children[0] ? read_in(*args->children[0], depth + 1) : nullptr;
            const Node* const f = called(e);
            for (std::size_t i = 0; f && args && i < args->children.size() && i < f->children[2]->children.size(); ++i) {
                const Node* const p = f->children[2]->children[i].get();
                if (!p || p->kind != NodeKind::ParamDecl || p->is_pack || p->children.empty() || !p->children[0]) return nullptr;
                if (args->children[i] && is_builtin(*p->children[0]))
                    if (const Node* const found = read_in(*args->children[i], depth + 1)) return found;
            }
            return nullptr;
        }
        default: return nullptr;
        }
    }
};

}  // namespace

void validate_constant_reads(const Node& root, SymbolTable& st, Diagnostics& diag) {
    EarlyReads(st, diag, root).check(root, &st.root());
}

namespace {

// Fold only calls within an enumerator initializer. The typed AST folder
// remains responsible for arithmetic, sibling references and enum promotion.
bool fold_enum_calls(Node& n, ir::Module& module, ir::ConstantEvaluator& backend,
                     Diagnostics& diag, bool in_initializer = false,
                     const Node* enum_decl = nullptr) {
    if (n.kind == NodeKind::EnumDecl) enum_decl = &n;
    if (n.kind == NodeKind::TemplateDecl || n.kind == NodeKind::RequiresExpr)
        return false;
    // Unevaluated operands and already-foldable short-circuit expressions
    // must not make an otherwise unused call run during this pass.
    if (in_initializer && (n.kind == NodeKind::SizeofExpr
        || n.kind == NodeKind::SizeofType || n.kind == NodeKind::DecltypeExpr
        || n.kind == NodeKind::NoexceptExpr
        || try_fold_constant(n, module.target.info))) return false;
    bool changed = false;
    for (std::size_t i = 0; i < n.children.size(); ++i) {
        auto& slot = n.children[i];
        if (!slot) continue;
        const bool inside = in_initializer
            || (n.kind == NodeKind::Enumerator && i > 0);
        changed = fold_enum_calls(*slot, module, backend, diag, inside, enum_decl) || changed;
        if (inside && (slot->kind == NodeKind::SizeofExpr
                       || slot->kind == NodeKind::SizeofType)) {
            if (auto folded = try_fold_constant(*slot, module.target.info)) {
                slot = std::move(folded);
                changed = true;
            }
        }
        // #1840 — an operator pinned to an operator function is a call.
        if (inside && (slot->kind == NodeKind::BinaryOp || slot->kind == NodeKind::UnaryOp)
            && ((slot->resolved_decl && slot->resolved_decl->kind == DeclKind::Function)
                || provable_user_operator(*slot, enum_decl, 0))) {
            if (auto folded = try_fold_via_backend(*slot, module, backend, diag)) {
                slot = std::move(folded);
                changed = true;
            }
            continue;
        }
        if (!inside || slot->kind != NodeKind::CallExpr
            || slot->children.empty() || !slot->children[0]) continue;
        const Declaration* d = slot->children[0]->resolved_decl;
        ir::Function* fn = d ? find_function_by_ast(module, d->ast_node) : nullptr;
        if (!fn || (!fn->is_constexpr && !fn->is_consteval)) continue;
        if (auto folded = try_fold_via_backend(*slot, module, backend, diag)) {
            slot = std::move(folded);
            changed = true;
        }
    }
    return changed;
}

// Does `e` read a variable whose value only the running program has?
bool reads_a_run_time_variable(const Node& e) {
    if (e.kind == NodeKind::SizeofExpr || e.kind == NodeKind::SizeofType || e.kind == NodeKind::DecltypeExpr
        || e.kind == NodeKind::NoexceptExpr || e.kind == NodeKind::LambdaExpr) return false;
    const Declaration* const d = e.resolved_decl;
    if (e.kind == NodeKind::NameRef && d && d->kind == DeclKind::Variable && !d->is_constexpr && d->ast_node
        && is_run_time_variable(*d->ast_node)) return true;
    return std::any_of(e.children.begin(), e.children.end(),
                       [](const NodePtr& c) { return c && reads_a_run_time_variable(*c); });
}

// Does `value` call a function that no constant expression may call?
bool calls_a_run_time_function(const ir::IrNode& value) {
    if (const ir::Function* const f = value.callee)
        if (f->never_constant || (!f->is_constexpr && !f->is_consteval && !f->implicitly_declared
                                  && !(f->ast_back && f->ast_back->is_defaulted)
                                  && !(f->owning_class && f->owning_class->name.substr(0, 9) == "__lambda_")))
            return true;
    return std::any_of(value.children.begin(), value.children.end(),
                       [](const ir::IrNodePtr& c) { return c && calls_a_run_time_function(*c); });
}

// Has `value` a variable of the function around it? There is none when the backend is asked, and it reads as zero.
bool reads_a_variable_from_outside(const ir::IrNode& value) {
    std::unordered_set<const ir::Variable*> own, read;
    const std::function<void(const ir::IrNode&)> walk = [&](const ir::IrNode& n) {
        if (n.var_ref) (n.kind == ir::IrKind::VarRef ? read : own).insert(n.var_ref);
        for (const auto& c : n.children)
            if (c) walk(*c);
    };
    walk(value);
    return std::any_of(read.begin(), read.end(), [&](const ir::Variable* v) { return !own.count(v); });
}

using UnreadConstants = std::unordered_map<const Node*, const ir::IrNode*>;

bool fold_unread_constants(Node& n, const UnreadConstants& unread, InstanceRegistry& registry,
                           ir::Module& module, ir::ConstantEvaluator& backend) {
    bool changed = false;
    for (NodePtr& slot : n.children) {
        if (!slot) continue;
        const auto found = unread.find(slot.get());
        if (found == unread.end()) {
            changed = fold_unread_constants(*slot, unread, registry, module, backend) || changed;
            continue;
        }
        const ir::IrNode& ir = *found->second;
        if (never_constant_in(*slot) || non_constant_call_in(*slot, module, 0) || reads_a_run_time_variable(*slot)
            || calls_a_run_time_function(ir) || reads_a_variable_from_outside(ir)) continue;
        NodePtr value;
        try {
            value = value_to_literal(backend.evaluate_expr(ir), *slot, module.target.info, ir.type);
        } catch (const std::exception&) {   // not a constant
        }
        // A width or an alignment below zero stays an error, a bound that is not above it, too.
        if (!value || (n.kind != NodeKind::Enumerator && value->kind == NodeKind::IntegerLit
                       && value->int_value < (n.kind == NodeKind::ArrayType ? 1 : 0)))
            continue;
        registry.retire(std::move(slot));
        slot = std::move(value);
        changed = true;
    }
    return changed;
}

} // namespace

bool fold_unread_constants_with_backend(Node& root, InstanceRegistry& registry,
                                        ir::Module& module, ir::ConstantEvaluator& backend) {
    UnreadConstants unread;
    for (const auto& constant : module.unread_constants)
        if (constant.value) unread.emplace(constant.written, constant.value.get());
    if (unread.empty()) return false;
    bool changed = fold_unread_constants(root, unread, registry, module, backend);
    for (const auto& inst : registry.entries())
        if (inst && !inst->pruned && inst->tree)
            changed = fold_unread_constants(*inst->tree, unread, registry, module, backend) || changed;
    return changed;
}

bool fold_enum_constants_with_backend(Node& root, InstanceRegistry& registry,
                                      ir::Module& module, ir::ConstantEvaluator& backend,
                                      Diagnostics& diag) {
    bool changed = fold_enum_calls(root, module, backend, diag);
    for (const auto& inst : registry.entries()) {
        if (inst && !inst->pruned && inst->tree)
            changed = fold_enum_calls(*inst->tree, module, backend, diag) || changed;
    }
    return changed;
}

namespace {
// wave d21 r2 — a call `dx<5>()` of a function template whose trailing
// non-type parameter defaults to a value computed by a call on an earlier
// one (`template <int N, int M = cx(N)>`). Deduction substitutes the
// default but has no evaluator for the call before lowering, so the
// default stays `cx(5)`, which no instance key may spell (#1228): the
// call was left unresolved ("call target unresolved: dx<...>"). A class
// template's id gets its defaults written into the id itself and folded
// by the pass below; this is the same for the function template's id:
// with the backend, substitute the explicit arguments into each such
// default in order, evaluate it, and append the value — the argument the
// default supplies, written out — so `resolve_overloads#2` deduces
// `dx<5, 15>`.
// Only a call nothing resolved, whose explicit arguments are all values;
// it stops at the first parameter that is not a non-type one with a
// default the backend folds.
bool append_backend_folded_defaults(Node& call, ir::Module& module,
                                    ir::ConstantEvaluator& backend, Diagnostics& diag) {
    if (call.kind != NodeKind::CallExpr || call.resolved_decl
        || call.children.empty() || !call.children[0]) return false;
    Node& tid = *call.children[0];
    if (tid.kind != NodeKind::TemplateId || tid.resolved_decl
        || tid.children.size() < 2 || !tid.children[0] || !tid.children[1]
        || tid.children[1]->kind != NodeKind::TemplateArgList) return false;
    const Declaration* d = tid.children[0]->resolved_decl;
    if (!d || d->kind != DeclKind::Function || !d->template_decl_node)
        return false;
    const Node* params = nullptr;
    for (const auto& c : d->template_decl_node->children) {
        if (c && c->kind == NodeKind::TemplateParamList) { params = c.get(); break; }
    }
    if (!params) return false;
    Node& args = *tid.children[1];
    if (args.children.size() >= params->children.size()) return false;
    std::unordered_map<std::string_view, const Node*> bound;
    for (std::size_t i = 0; i < args.children.size(); ++i) {
        const Node* a = args.children[i].get();
        const Node* p = params->children[i].get();
        if (!a || !p || !is_template_arg_literal(*a) || p->is_pack) return false;
        const Node* name = ast_helpers::template_param_name_node(*p);
        if (name) bound[name->text] = a;
    }
    std::function<void(NodePtr&)> subst = [&](NodePtr& slot) {
        if (!slot) return;
        if (slot->kind == NodeKind::NameRef
            && (slot->is_dependent
                || (slot->resolved_decl
                    && slot->resolved_decl->kind == DeclKind::TemplateParam))) {
            auto it = bound.find(slot->text);
            if (it != bound.end()) { slot = deep_copy(*it->second); return; }
        }
        for (auto& c : slot->children) subst(c);
    };
    bool changed = false;
    for (std::size_t i = args.children.size(); i < params->children.size(); ++i) {
        const Node* p = params->children[i].get();
        if (!p || p->kind != NodeKind::TemplateNonTypeParam || p->is_pack) break;
        const Node* dflt = ast_helpers::template_param_default(*p);
        if (!dflt) break;
        NodePtr value = deep_copy(*dflt);
        subst(value);
        if (!value || tree_has_dependent_name_ref(*value)) break;
        NodePtr folded = is_template_arg_literal(*value)
            ? std::move(value) : fold_template_arg(*value, module.target.info);
        if (!folded) folded = try_fold_via_backend(*value, module, backend, diag);
        if (!folded || !is_template_arg_literal(*folded)) break;
        if (const Node* name = ast_helpers::template_param_name_node(*p))
            bound[name->text] = folded.get();
        args.children.push_back(std::move(folded));
        changed = true;
    }
    return changed;
}

// `get<index_of<T, Ts...>::value>(v)` that is bound to its instance: the value of
// the argument was known when the instance was chosen, so its spelling is nothing
// that the instances or the lowering would have to be made anew for.
bool names_a_made_function(const Node& template_id) {
    const Declaration* d = template_id.resolved_decl;
    return d && d->kind == DeclKind::Function && d->is_specialization;
}

// `Pick<n>::value` with `constexpr bool n = narrow('a');` was bound to a member of an instance `Pick<n>`,
// made from the primary template before `n` had its value. The members of `Pick<false>` are others.
void unbind_members_of_other_instance(Node& name, const target::TargetInfo& ti) {
    if (name.kind != NodeKind::QualifiedName) return;
    const Node* id = nullptr;
    for (auto& c : name.children) {
        if (!c) continue;
        if (c->kind == NodeKind::TemplateId) { id = c.get(); continue; }
        const Declaration* const member = c->resolved_decl ? c->resolved_decl : name.resolved_decl;
        const Scope* const scope = id && member ? member->owning_scope : nullptr;
        const Declaration* const owner = scope && scope->kind == ScopeKind::Class ? scope->owning_decl : nullptr;
        std::string key;
        if (!owner || owner->name.find('<') == std::string_view::npos || !canonical::spell(*id, key, ti)) return;
        const std::string_view made = owner->name;
        const std::size_t shorter = std::min(key.size(), made.size());
        if (std::string_view(key).substr(key.size() - shorter) == made.substr(made.size() - shorter)) return;
        name.resolved_decl = nullptr;
        c->resolved_decl = nullptr;
    }
}

// `Q<char[g(7)]>`: the bounds in `type`, a template argument, whose value only the backend can tell.
bool fold_bounds_in_argument(Node& type, ir::Module& module, ir::ConstantEvaluator& backend, InstanceRegistry* registry) {
    if (type.kind == NodeKind::DecltypeExpr) return false;
    bool changed = false;
    for (std::size_t i = 0; i < type.children.size(); ++i) {
        NodePtr& slot = type.children[i];
        if (!slot) continue;
        changed = fold_bounds_in_argument(*slot, module, backend, registry) || changed;
        if (i != 1 || !array_bound_wants_evaluation(type, module.target.info)) continue;
        Diagnostics unused;
        NodePtr bound = try_fold_via_backend(*slot, module, backend, unused);
        if (!bound || bound->kind != NodeKind::IntegerLit || bound->int_value < 1) continue;
        if (registry) registry->retire(std::move(slot));
        slot = std::move(bound);
        changed = true;
    }
    return changed;
}

// `owner` — as in `fold_template_arg_constants_q` (#2698).
bool fold_template_arg_constants_with_backend_rec(Node& n,
                                                  SymbolTable& st,
                                                  ir::Module& module,
                                                  ir::ConstantEvaluator& backend,
                                                  Diagnostics& diag,
                                                  const Node* owner) {
    bool changed = false;
    // `using A = char[g(7)];`, and `Q<A>`.
    if (ast_helpers::alias_target_of(n)) changed = fold_bounds_in_argument(n, module, backend, nullptr);
    if (n.kind == NodeKind::TemplateArgList) {
        for (std::size_t i = 0; i < n.children.size(); ++i) {
            Node& arg = *n.children[i];
            if (is_template_arg_literal(arg)) continue;
            if (owner && template_arg_binds_object(*owner, i)) continue;
            changed = fold_bounds_in_argument(arg, module, backend, nullptr) || changed;
            // `sizeof(conditional_t<(f(2) > 3), long, short>) == 8` hangs on the value of `f(2)`.
            if (calls_in_a_template_argument(arg)
                && fold_template_arg_constants_with_backend_rec(arg, st, module, backend, diag, nullptr)) changed = true;
            // Cheap path first: pure-literal arithmetic, then what the symbol table knows — `narrow` of
            // `constexpr bool narrow = [](auto x) { return sizeof(x) == 4; }('a');` has a value only for
            // a reader that can ask for the size.
            NodePtr known = fold_template_arg(arg, module.target.info);
            if (!known) known = fold_template_arg(arg, st);
            if (known) {
                n.children[i] = std::move(known);
                changed = true;
                continue;
            }
            // Backend path — lower the expression and execute.
            std::string why;
            if (auto folded = try_fold_via_backend(arg, module, backend, diag, &why)) {
                n.children[i] = std::move(folded);
                changed = true;
                continue;
            }
            // #708 — the fold failed; report it when the reason is a
            // manifestly non-constant call, in the argument itself or in a
            // spliced initializer.
            if (const Node* call = non_constant_call_in(arg, module, 0)) {
                std::unordered_set<const Node*> written;
                collect_subtree(arg, written);
                diag.error(loc_of_node(arg),
                    std::string("template argument is not a constant expression: it ")
                    + (written.count(call) ? "calls" : "names a constant object initialized by a call to")
                    + " a function that is not 'constexpr'");
            } else if (never_constant_in(arg)) {
                diag.error(loc_of_node(arg), "template argument is not a constant expression:"
                                             " it asks for the order of two variables in memory");
            } else if (!why.empty()) {
                diag.error(loc_of_node(arg), "template argument is not a constant expression: " + why);
            }
        }
    }
    const Node* child_owner = n.kind == NodeKind::TemplateId ? &n : nullptr;
    for (auto& c : n.children) {
        if (c) {
            if (fold_template_arg_constants_with_backend_rec(
                    *c, st, module, backend, diag, child_owner)) {
                changed = true;
                unbind_members_of_other_instance(n, module.target.info);
            }
        }
    }
    if (n.kind == NodeKind::CallExpr
        && append_backend_folded_defaults(n, module, backend, diag)) {
        changed = true;
    }
    return changed;
}
}  // namespace

bool fold_template_arg_constants_with_backend(Node& n, SymbolTable& st,
                                                ir::Module& module,
                                                ir::ConstantEvaluator& backend,
                                                Diagnostics& diag) {
    return fold_template_arg_constants_with_backend_rec(n, st, module, backend,
                                                        diag, nullptr);
}

namespace {

bool fold_instance_args_rec(Node& n, ir::Module& module,
                                 ir::ConstantEvaluator& backend,
                                 InstanceRegistry& registry,
                                 const Node* owner = nullptr) {
    bool changed = ast_helpers::alias_target_of(n) && fold_bounds_in_argument(n, module, backend, &registry);
    if (n.kind == NodeKind::TemplateArgList && !(owner && names_a_made_function(*owner))) {
        for (std::size_t i = 0; i < n.children.size(); ++i) {
            NodePtr& slot = n.children[i];
            if (!slot || is_template_arg_literal(*slot)) {
                continue;
            }
            // #2698 — a reference parameter's argument names an object.
            if (owner && template_arg_binds_object(*owner, i)) continue;
            changed = fold_bounds_in_argument(*slot, module, backend, &registry) || changed;
            // `sizeof(conditional_t<(f(2) > 3), long, short>) == 8` hangs on the value of `f(2)`.
            if (calls_in_a_template_argument(*slot) && fold_instance_args_rec(*slot, module, backend, registry)) changed = true;
            Diagnostics unused;
            if (NodePtr folded =
                    try_fold_via_backend(*slot, module, backend, unused)) {
                registry.retire(std::move(slot));
                slot = std::move(folded);
                changed = true;
            }
        }
    }
    const Node* child_owner = n.kind == NodeKind::TemplateId ? &n : nullptr;
    for (auto& c : n.children) {
        if (c && fold_instance_args_rec(*c, module, backend, registry,
                                        child_owner)) {
            changed = true;
            unbind_members_of_other_instance(n, module.target.info);
        }
    }
    return changed;
}

}  // namespace

bool fold_instance_template_args_with_backend(InstanceRegistry& registry,
                                                   ir::Module& module,
                                                   ir::ConstantEvaluator& backend) {
    bool any = false;
    for (const auto& inst : registry.entries()) {
        if (!inst || inst->pruned || !inst->tree) continue;
        if (fold_instance_args_rec(*inst->tree, module, backend,
                                        registry)) {
            inst->scan_done = false;
            inst->awaits_variable_pick = true;   // `same<Is<f(N)>, Is<4>>`: `Is<4>` now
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

// The folded value of the immediate invocation `call` as a prvalue of the
// function's return type when that type is an ENUMERATION: `(E)2`, never
// the bare `2` — [expr.call]/14, the call's type is the return type, and
// the enumeration is a type of its own ([dcl.enum]/1). The literal alone
// made `over(en())` re-resolve to `over(int)` once the fold replaced the
// call (an integral literal is an exact match for `int` only), while the
// same function declared `constexpr` (never folded) called `over(E)`. The
// cast's type is the function's own declared return type, already
// resolved (an `auto` return reads as its deduced type by now); a
// dependent or unspelled one keeps the literal.
NodePtr enum_typed_consteval_result(NodePtr lit, const Node& call,
                                    ir::Module& m) {
    const Node& callee = *call.children[0];
    const Node* fdef = callee.resolved_decl->ast_node;
    const ir::Function* fn = find_function_by_ast(m, fdef);
    if (!fn || !fn->return_type || !fn->return_type->enum_of) return lit;
    if (fdef->kind != NodeKind::FuncDef || fdef->children.empty()
        || !fdef->children[0]) return lit;
    const Node& rt = *fdef->children[0];
    if (rt.is_dependent
        || (rt.kind != NodeKind::NameRef && rt.kind != NodeKind::QualifiedName)
        || !rt.resolved_decl) return lit;
    auto cast = std::make_unique<Node>();
    cast->kind = NodeKind::CastExpr;
    cast->start_loc = call.start_loc;
    cast->end_loc = call.end_loc;
    cast->children.push_back(deep_copy(rt));
    cast->children.push_back(std::move(lit));
    return cast;
}

// Whose address is an operand: that of an object with a constant address, or of any variable.
enum class Addressed { Constant, AnyVariable };
bool constant_operand_for_fold(const Node& a, ir::Module& m, int depth, Addressed addressed = Addressed::Constant);

// The type of the object that `a` names, a variable or a part of one, which is read by no step to it:
// `x`, `x.m`, `x[2]`. Null: `a` is something else, or it is not known.
ir::TypePtr named_object_type(const Node& a, const ir::Module& m) {
    const Node* const object = a.children.empty() ? nullptr : a.children[0].get();
    switch (a.kind) {
        case NodeKind::ParenExpr:
            return object && a.children.size() == 1 ? named_object_type(*object, m) : nullptr;
        case NodeKind::NameRef:
        case NodeKind::QualifiedName: {
            const Declaration* const d = constant_name_decl(a);
            if (!d || d->kind != DeclKind::Variable || !d->ast_node) return nullptr;
            const auto type_of = [&](const auto& variables) -> ir::TypePtr {
                for (const auto& v : variables)
                    if (v && v->ast_back == d->ast_node && v->type && v->type->kind != ir::TypeKind::Reference) return v->type;
                return nullptr;
            };
            for (const auto& f : m.functions) {
                if (!f) continue;
                if (const ir::TypePtr t = type_of(f->params)) return t;
                if (const ir::TypePtr t = type_of(f->locals)) return t;
            }
            return type_of(m.globals);
        }
        case NodeKind::MemberAccess: {
            const Node* const member = a.children.size() == 2 ? a.children[1].get() : nullptr;
            if (!object || a.punct_id != PunctuatorId::Dot || !member || member->kind != NodeKind::NameRef) return nullptr;
            const ir::TypePtr t = named_object_type(*object, m);
            if (!t || t->kind != ir::TypeKind::Struct || !t->class_def || !t->class_def->flattened) return nullptr;
            ir::TypePtr found = nullptr;
            for (const ir::Field& f : t->class_def->fields) {
                if (f.name != member->text) continue;
                if (found || !f.type || f.type->kind == ir::TypeKind::Reference) return nullptr;
                found = f.type;
            }
            return found;
        }
        case NodeKind::SubscriptExpr: {
            const Node* const index = a.children.size() == 2 ? a.children[1].get() : nullptr;
            const ir::TypePtr t = object && index && !a.resolved_decl ? named_object_type(*object, m) : nullptr;
            return t && t->kind == ir::TypeKind::Array && index->kind == NodeKind::IntegerLit && index->int_value >= 0
                    && static_cast<unsigned long long>(index->int_value) < static_cast<unsigned long long>(t->array.size)
                ? t->array.elem : nullptr;
        }
        default:
            return nullptr;
    }
}

// Does the name `a` denote a `constexpr` variable — its initialisation was a
// constant expression, so it may be read or bound by reference inside one
// ([expr.const]/4, /5.9) — or a function? With `address`, also a variable of
// static storage duration: a pointer to one is a constant ([expr.const]/13).
bool names_constant_object(const Node& a, bool address = false) {
    if (a.kind != NodeKind::NameRef && a.kind != NodeKind::QualifiedName) return false;
    const Declaration* d = constant_name_decl(a);
    if (!d) return false;
    if (d->kind == DeclKind::Function) return true;
    const Node* var = d->kind == DeclKind::Variable ? d->ast_node.get() : nullptr;
    if (!var || var->kind != NodeKind::VarDecl || var->children.empty()) return false;
    if (address && (d->is_static_local || d->is_static_member
                    || (d->owning_scope
                        && (d->owning_scope->kind == ScopeKind::Namespace
                            || d->owning_scope->kind == ScopeKind::Global)))) return true;
    return d->is_constexpr && !volatile_object_type(var->children[0].get());
}

// Can a constant expression run a constructor of `cls` with arguments: an
// aggregate runs none, another class has to declare a constexpr one (a
// constructor template counts, whatever it declares).
bool has_constexpr_construction(const Declaration* cls) {
    const Node* body = class_body_of(cls);
    if (!body) return false;
    if (is_aggregate_class(cls)) return true;
    for (const auto& m : body->children) {
        const Node* member = m ? peel_member(m.get()) : nullptr;
        if (!member) continue;
        if (member->kind == NodeKind::TemplateDecl && template_wraps_ctor(*member)) return true;
        if (!is_ctor_node(*member) || m->kind != NodeKind::DeclModifierList) continue;
        for (const auto& c : m->children)
            if (c && c->kind == NodeKind::TokenKw
                && (c->keyword_id == KeywordId::Constexpr
                    || c->keyword_id == KeywordId::Consteval)) return true;
    }
    return false;
}

// wave d21 r2 — is `a` a constant expression the fold's own lowering
// (`lower_for_fold`, scalars only) cannot represent: a prvalue of class type
// made from constant operands (`C{1}`, `S(1)`, `mk(1)`), a `constexpr` object
// of any type, a subobject of one, an address, a string literal, a function,
// a lambda without captures. The value stays unknown, so what a constexpr
// function or constructor does with its arguments is not judged here.
bool constant_aggregate_operand(const Node& a, ir::Module& m, int depth, Addressed addressed) {
    if (depth > 16) return false;
    const auto operands = [&](std::size_t from) {
        for (std::size_t i = from; i < a.children.size(); ++i)
            if (!a.children[i] || !constant_operand_for_fold(*a.children[i], m, depth + 1, addressed))
                return false;
        return a.children.size() > from;
    };
    switch (a.kind) {
        case NodeKind::StringLit:
        case NodeKind::NullPtrLit:
        case NodeKind::FloatLit:
            return true;
        case NodeKind::NameRef:
        case NodeKind::QualifiedName:
            return names_constant_object(a);
        case NodeKind::LambdaExpr:
            return !a.children.empty() && a.children[0]
                && a.children[0]->kind == NodeKind::CaptureList && a.children[0]->children.empty()
                && a.children[0]->keyword_id == KeywordId::Invalid
                && a.children[0]->punct_id == PunctuatorId::Invalid;
        case NodeKind::InitList:
        case NodeKind::ArgList:
            return a.children.empty() || operands(0);
        case NodeKind::ParenExpr:
        case NodeKind::BinaryOp:
        case NodeKind::TernaryExpr:
        case NodeKind::SubscriptExpr:
            return !rules::is_assign_punct(a.punct_id) && operands(0);
        case NodeKind::CastExpr:
        case NodeKind::NamedCast:
            return operands(1);
        case NodeKind::UnaryOp:
            if (a.punct_id == PunctuatorId::Amp && a.children.size() == 1 && a.children[0]
                && (names_constant_object(*a.children[0], /*address=*/true)
                    || (addressed == Addressed::AnyVariable && !a.resolved_decl && named_object_type(*a.children[0], m))))
                return true;
            return a.punct_id != PunctuatorId::PlusPlus && a.punct_id != PunctuatorId::MinusMinus
                && operands(0);
        case NodeKind::MemberAccess:   // `q.p`, `r->p`: a member of a constant object
            return !a.children.empty() && a.children[0]
                && constant_aggregate_operand(*a.children[0], m, depth + 1, addressed);
        case NodeKind::CallExpr: {
            if (a.children.size() < 2 || !a.children[0] || !a.children[1]
                || !constant_aggregate_operand(*a.children[1], m, depth + 1, addressed)) return false;
            const Node& head = *a.children[0];
            const Declaration* d = a.resolved_decl && a.resolved_decl->kind == DeclKind::Function
                ? a.resolved_decl : constant_name_decl(head);
            if (head.kind == NodeKind::MemberAccess
                && !constant_aggregate_operand(head, m, depth + 1, addressed)) return false;
            if (d && d->kind == DeclKind::Function) return d->is_constexpr || d->is_consteval;
            return has_constexpr_construction(plain_class_of(&head));
        }
        default:
            return false;
    }
}

bool constant_operand_for_fold(const Node& a, ir::Module& m, int depth, Addressed addressed) {
    // The fold lowers the call of any function (#708); not here.
    return (a.kind != NodeKind::CallExpr
            && lower_for_fold(a, m, 0, /*call_operand=*/true) != nullptr)
        || constant_aggregate_operand(a, m, depth, addressed);
}

// Can an object of the type `t` hold no address: neither of memory that a constant evaluation took,
// nor of a variable that ended with it ([expr.const]/14)?
bool holds_no_address(ir::TypePtr t) {
    if (!t || t->kind == ir::TypeKind::Pointer || t->kind == ir::TypeKind::Reference) return false;
    if (t->kind == ir::TypeKind::Array) return holds_no_address(t->array.elem);
    if (t->kind != ir::TypeKind::Struct) return true;
    return t->class_def && t->class_def->flattened && !t->class_def->incomplete
        && std::all_of(t->class_def->fields.begin(), t->class_def->fields.end(),
                       [](const ir::Field& f) { return holds_no_address(f.type); });
}

// wave d21 r2 — the immediate invocation `call` the fold cannot evaluate
// only because an argument is a constant aggregate (`cev(C{1})`) or the
// result is an object of a class (`table()`, a std::array), for which
// there is no literal: every argument is a constant expression. The call is left in place and runs as the constant
// evaluation it is (the interpreter evaluates an immediate function's
// body manifestly constant-evaluated, `enter_function`); a call with a
// non-constant argument (`sq(n)`) is still diagnosed.
bool immediate_call_with_objects(const Node& call, ir::Module& m) {
    if (call.children.size() < 2 || !call.children[1]
        || call.children[1]->kind != NodeKind::ArgList) return false;
    const Declaration* callee = call.children[0] ? call.children[0]->resolved_decl : nullptr;
    const ir::Function* fn = callee ? find_function_by_ast(m, callee->ast_node) : nullptr;
    bool object_made = fn && fn->return_type && fn->return_type->kind == ir::TypeKind::Struct
        && holds_no_address(fn->return_type);
    // The address of a variable that is no constant, or a reference to it, may be an argument of a function that
    // does not look at the variable: `consteval int size(const int (&a)[N])`, `pf(PA{&x})`.
    bool to_variables = false;
    std::vector<bool> outer;
    std::size_t index = 0;
    for (const auto& a : call.children[1]->children) {
        if (!a) return false;
        // A reference is bound to an object, and a parameter of class type is
        // one: the fold builds neither. What a pointer leads to is not in reach.
        const std::size_t i = index++;
        const ir::TypePtr pt = fn && i < fn->params.size() && fn->params[i]
            ? fn->params[i]->type : nullptr;
        const bool object = pt && (pt->kind == ir::TypeKind::Reference || pt->kind == ir::TypeKind::Pointer
                                   || pt->kind == ir::TypeKind::Struct);
        outer.push_back(pt && pt->kind == ir::TypeKind::Pointer);
        if (!object && lower_for_fold(*a, m, 0, /*call_operand=*/true)) continue;
        if (!constant_operand_for_fold(*a, m, 0)) {
            const ir::TypePtr named = pt ? named_object_type(*a, m) : nullptr;
            const bool leads_to_it = named
                && ((pt->kind == ir::TypeKind::Reference && !pt->ref_is_rvalue && pt->pointee == named)
                    || (pt->kind == ir::TypeKind::Pointer && named->kind == ir::TypeKind::Array
                        && pt->pointee == named->array.elem));
            if (!leads_to_it && !constant_operand_for_fold(*a, m, 0, Addressed::AnyVariable)) return false;
            to_variables = true;
            outer.back() = outer.back() || leads_to_it;
        }
        object_made = true;
    }
    return object_made
        && (!to_variables || (holds_no_address(fn->return_type) && ir::LeavesArgumentObjectsAlone()(*fn, outer)));
}

// `const int q = N + 1; sq(q)` in a template: the value of `q` waits for `N` ([temp.dep.constexpr]/2).
bool names_value_dependent_constant(const Node& n, int depth = 0) {
    if (depth > 8) return true;
    if (n.kind == NodeKind::NameRef && n.resolved_decl && n.resolved_decl->kind == DeclKind::Variable) {
        const Node* const var = n.resolved_decl->ast_node;
        const Node* const value = var && var->kind == NodeKind::VarDecl && var->children.size() > 2 ? var->children[2].get() : nullptr;
        if (value && (tree_has_dependent_name_ref(*value) || names_value_dependent_constant(*value, depth + 1))) return true;
    }
    return std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) {
        return c && names_value_dependent_constant(*c, depth); });
}

// #3281 — `sq(k)` in a lambda with `[=]` for `constexpr int k = 3;` around it: a name whose
// value alone is read is no odr-use ([basic.def.odr]/5), so `k` names the variable here,
// not the member of the closure.
bool bind_captured_constants(Node& n, SymbolTable& st) {
    bool any = false;
    const Declaration* const d = n.kind == NodeKind::NameRef ? n.resolved_decl : nullptr;
    if (d && d->owning_scope && d->owning_scope->kind == ScopeKind::Class && d->owning_scope->lambda_enclosing) {
        Node variable;
        variable.kind = NodeKind::NameRef;
        variable.resolved_decl = entity_behind_capture(st, *d, n.tu_order);
        if (variable.resolved_decl && constant_var_initializer(variable)) {
            n.resolved_decl = variable.resolved_decl;
            any = true;
        }
    }
    for (auto& c : n.children) any = (c && bind_captured_constants(*c, st)) || any;
    return any;
}

bool enforce_consteval_calls_rec(Node& n, const SymbolTable& st,
                                 ir::Module& module,
                                 ir::ConstantEvaluator& backend, Diagnostics& diag,
                                 bool in_template) {
    if (is_consteval_wrapper(n)) return false;
    // #3247 r2 — the closure class `lower_lambdas` hoisted from a lambda
    // in a template pattern, which every instantiation replaced with a
    // closure of its own (c6f5): a pattern body that is never lowered,
    // whose `N` names nothing outside the template it came from. Its
    // calls are checked in the instances' closures, as the primary's are.
    if (n.kind == NodeKind::ClassDecl) {
        const Scope* s = st.scope_for(&n);
        if (s && s->owning_decl
            && s->owning_decl->superseded_pattern_closure) return false;
    }
    // #3247 — [expr.const]/16-17: an immediate invocation in a template
    // is checked per SPECIALIZATION. While an argument is value-
    // dependent (`cf(N)`, `cf(sizeof(T))`, `cf(N + k)` in the primary)
    // it is no constant expression to evaluate yet: the primary's call
    // is neither folded nor diagnosed, and the instance's copy runs with
    // the substituted value. A non-dependent call in a template is
    // folded as before.
    in_template = in_template || n.kind == NodeKind::TemplateDecl;
    // A lambda-expression `lower_lambdas` gave a closure class (named in
    // its `text`) lowers to the construction of that closure: its
    // parameters and body were COPIED into the closure's call operator,
    // and only that copy is lowered and checked (above, or per
    // specialization for a generic lambda's operator template). The
    // original is a dead duplicate — in `[](auto x) { return sq(sizeof(x));
    // }` its `x` is the `auto` parameter of no template at all. Its
    // captures' initialisers are evaluated where the expression is.
    const bool closure_expr =
        n.kind == NodeKind::LambdaExpr && !n.text.empty();
    bool changed = false;
    for (std::size_t i = 0; i < n.children.size(); ++i) {
        auto& slot = n.children[i];
        if (!slot) continue;
        if (closure_expr && (slot->kind == NodeKind::Block
                             || slot->kind == NodeKind::ParamList)) continue;
        if (in_template && slot->kind == NodeKind::CallExpr
            && (tree_has_dependent_name_ref(*slot)
                || expr_is_dependent_in_pattern(*slot)
                || names_value_dependent_constant(*slot))) {
            if (enforce_consteval_calls_rec(*slot, st, module, backend, diag,
                                            in_template)) {
                changed = true;
            }
            continue;
        }
        // Try the consteval rewrite at this slot first. A successful
        // fold replaces the CallExpr with a literal — recursion below
        // then walks the literal harmlessly. Failed fold emits a
        // diagnostic and leaves the call so downstream surfaces
        // whatever it can.
        if (slot->kind == NodeKind::CallExpr
            && is_consteval_callee(*slot, module)) {
            std::string why;
            const NodePtr copy = deep_copy(*slot);
            const Node& call = bind_captured_constants(*copy, const_cast<SymbolTable&>(st)) ? *copy : *slot;
            if (auto folded =
                    try_fold_via_backend(call, module, backend, diag, &why)) {
                slot = enum_typed_consteval_result(std::move(folded),
                                                   *slot, module);
                changed = true;
                continue;
            }
            if (!why.empty() || !immediate_call_with_objects(call, module))
                diag.error(loc_of_node(*slot),
                    "consteval function call could not be evaluated at"
                    " compile time");
        }
        if (enforce_consteval_calls_rec(*slot, st, module, backend, diag,
                                        in_template)) {
            changed = true;
        }
    }
    return changed;
}

// The same in the instances of templates, which are not in the tree of the program ([expr.const]/17): an argument taken
// by value that reads a parameter of the function around the call, or a variable of it that is not const, is no constant.
class ImmediateCallsInInstances {
public:
    ImmediateCallsInInstances(SymbolTable& st, ir::Module& m, const Node& root) : st_(st), m_(m) { collect(root); }

    void run() {
        const auto bodies = instance_bodies();
        for (const ir::Function* f : bodies) note_lambdas(*f->ast_back, st_.scope_for(f->ast_back));
        for (const ir::Function* f : bodies) {
            fn_ = f;
            read(*f->ast_back);
        }
    }

private:
    static bool is_body(const Node& n) {
        return n.kind == NodeKind::FuncDef || n.kind == NodeKind::CtorDef || n.kind == NodeKind::DtorDef;
    }

    void collect(const Node& n) {
        if (is_body(n)) written_.insert(&n);
        for (const auto& c : n.children) if (c) collect(*c);
    }

    // A `constexpr` one is an immediate function itself then ([expr.const]/18), and so is the call operator of a lambda.
    std::vector<const ir::Function*> instance_bodies() const {
        std::vector<const ir::Function*> bodies;
        for (const auto& f : m_.functions)
            if (f && f->ast_back && is_body(*f->ast_back) && !written_.count(f->ast_back) && !f->is_constexpr && !f->is_consteval
                && !is_of_a_closure(st_.scope_for(f->ast_back))
                && !tree_has_dependent_name_ref(*f->ast_back)) bodies.push_back(f.get());
        return bodies;
    }

    static bool is_of_a_closure(const Scope* s) {
        while (s && s->kind != ScopeKind::Class) s = s->parent;
        return s && s->ast_node && is_closure_class_decl(*s->ast_node);
    }

    static bool is_scalar(const Node* type, SymbolTable& st, const Scope* scope) {
        type = type ? peel_type_alias_chain(type, st, scope, st.instance_registry()) : nullptr;
        return type && (type->kind == NodeKind::PointerType || int_kind_of(*type)
                        || (type->kind == NodeKind::BuiltinType && float_kind_of(*type, st.target_info())));
    }

    // Is `d` an object of a function whose value no constant expression can read ([expr.const]/5.9)?
    bool is_run_time_object(const Declaration* d) const {
        if (!d || d->kind != DeclKind::Variable || d->is_constexpr || !d->ast_node || !d->owning_scope
            || (d->owning_scope->kind != ScopeKind::Function && d->owning_scope->kind != ScopeKind::Block)
            || (d->ast_node->kind != NodeKind::ParamDecl && d->ast_node->kind != NodeKind::VarDecl)) return false;
        const Node* const type = d->ast_node->children.empty() ? nullptr : d->ast_node->children[0].get();
        const bool constant = d->ast_node->kind == NodeKind::VarDecl
            && value_category::is_cv_qualified_type(type, KeywordId::Const, {});
        return !constant && is_scalar(type, st_, d->owning_scope);
    }

    // A lambda whose body calls a `consteval` function with what it captured, or with a parameter, is an immediate
    // function itself ([expr.const]/18): then it is a call of the lambda that has to be a constant expression.
    struct Immediate {
        std::unordered_set<std::string_view> captured;   // the run-time objects around it
        bool of_captured = false;                        // no call of it is a constant expression
        bool of_a_parameter = false;
    };

    void note_lambdas(const Node& n, const Scope* s) {
        if (n.kind == NodeKind::TemplateDecl) return;
        const Scope* const around = s;
        if (const Scope* const own = st_.scope_for(&n)) s = own;
        if (n.kind == NodeKind::LambdaExpr && !n.text.empty() && !is_generic_lambda(n)) {
            Immediate lambda;
            for (const NodePtr& part : n.children) {
                if (!part || part->kind != NodeKind::CaptureList) continue;
                for (const NodePtr& c : part->children) {
                    const Node* const name = c && c->kind == NodeKind::Capture && !c->is_pack && c->children.size() == 1
                        ? c->children[0].get() : nullptr;
                    if (!name || name->kind != NodeKind::NameRef) continue;
                    LookupRequest request;
                    request.path.push_back(name->text);
                    request.from_scope = const_cast<Scope*>(around);
                    request.kind = LookupKind::Ordinary;
                    const LookupResult found = lookup_declared_before(st_, request, name->tu_order);
                    if (!found.is_ambiguous && found.candidates.size() == 1 && is_run_time_object(found.candidates[0]))
                        lambda.captured.insert(name->text);
                }
            }
            for (const NodePtr& part : n.children) if (part && part->kind == NodeKind::Block) note_calls(*part, lambda);
            if (lambda.of_captured || lambda.of_a_parameter) lambdas_.emplace(n.text, std::move(lambda));
        }
        for (const auto& c : n.children) if (c) note_lambdas(*c, s);
    }

    void note_calls(const Node& n, Immediate& lambda) const {
        if (n.kind == NodeKind::LambdaExpr || n.kind == NodeKind::ClassDecl || n.kind == NodeKind::TemplateDecl
            || n.kind == NodeKind::DecltypeExpr || n.kind == NodeKind::RequiresExpr || is_consteval_wrapper(n)) return;
        if (const Declaration* const callee = consteval_callee(n))
            for (std::size_t i = 0; i < n.children[1]->children.size(); ++i) {
                const Node* const argument = n.children[1]->children[i].get();
                if (!argument || !takes_a_value(*callee, i)) continue;
                lambda.of_captured = lambda.of_captured || reads(*argument, [&](const Node& name) {
                    const Declaration* const d = name.resolved_decl;
                    return d && lambda.captured.count(name.text)
                        && ((d->ast_node && d->ast_node->kind == NodeKind::Capture)
                            || (d->owning_scope && d->owning_scope->kind == ScopeKind::Class));   // the member of the closure
                });
                lambda.of_a_parameter = lambda.of_a_parameter || reads(*argument, [&](const Node& name) {
                    const Declaration* const d = name.resolved_decl;
                    return is_run_time_object(d) && d->ast_node->kind == NodeKind::ParamDecl;
                });
            }
        for (const auto& c : n.children) if (c) note_calls(*c, lambda);
    }

    static const Declaration* consteval_callee(const Node& n) {
        const Declaration* const callee = n.kind != NodeKind::CallExpr || n.children.size() != 2 || !n.children[0] || !n.children[1]
            ? nullptr : n.resolved_decl ? n.resolved_decl : n.children[0]->resolved_decl;
        return callee && callee->kind == DeclKind::Function && callee->is_consteval ? callee : nullptr;
    }

    // Does the value of `e` need that of a name for which `wanted` holds?
    template <class Wanted> static bool reads(const Node& e, const Wanted& wanted) {
        switch (e.kind) {
        case NodeKind::NameRef:
            return wanted(e);
        case NodeKind::ParenExpr: case NodeKind::CastExpr: case NodeKind::NamedCast:
            return !e.children.empty() && e.children.back() && reads(*e.children.back(), wanted);
        case NodeKind::UnaryOp:
            return e.punct_id != PunctuatorId::Amp && e.children.size() == 1 && e.children[0] && reads(*e.children[0], wanted);
        case NodeKind::BinaryOp:   // the right operand of `&&` and `||` may not be evaluated
            return !e.resolved_decl && e.children.size() == 2 && e.children[0] && e.children[1]
                && (reads(*e.children[0], wanted)
                    || (e.punct_id != PunctuatorId::LogicalAnd && e.punct_id != PunctuatorId::LogicalOr
                        && reads(*e.children[1], wanted)));
        default:
            return false;
        }
    }
    bool reads_a_run_time_object(const Node& e) const {
        return reads(e, [&](const Node& name) { return is_run_time_object(name.resolved_decl); });
    }

    bool takes_a_value(const Declaration& callee, std::size_t i) const {
        const Node* f = callee.ast_node;
        while (f && (f->kind == NodeKind::TemplateDecl || f->kind == NodeKind::DeclModifierList) && !f->children.empty())
            f = f->children.back().get();
        if (!f) return false;
        for (const auto& c : f->children)
            if (c && c->kind == NodeKind::ParamList)
                return i < c->children.size() && c->children[i] && c->children[i]->kind == NodeKind::ParamDecl
                    && !c->children[i]->children.empty() && is_scalar(c->children[i]->children[0].get(), st_, callee.owning_scope);
        return false;
    }

    bool call_is_no_constant(const Node& call) const {
        const auto& arguments = call.children[1]->children;
        const auto reads_any = [&](const Declaration& callee) {
            for (std::size_t i = 0; i < arguments.size(); ++i)
                if (arguments[i] && takes_a_value(callee, i) && reads_a_run_time_object(*arguments[i])) return true;
            return false;
        };
        if (const Declaration* const callee = consteval_callee(call)) return reads_any(*callee);
        const Declaration* const callee = call.resolved_decl ? call.resolved_decl : call.children[0]->resolved_decl;
        const Declaration* const closure = callee && callee->kind == DeclKind::Function && callee->owning_scope
                && callee->owning_scope->kind == ScopeKind::Class ? callee->owning_scope->owning_decl : nullptr;
        const auto lambda = closure ? lambdas_.find(closure->name) : lambdas_.end();
        return lambda != lambdas_.end() && (lambda->second.of_captured || reads_any(*callee));
    }

    void read(const Node& n) {
        // A lambda that calls one becomes immediate itself ([expr.const]/18): only a call of it can be wrong.
        if (n.kind == NodeKind::LambdaExpr || n.kind == NodeKind::ClassDecl || n.kind == NodeKind::TemplateDecl
            || n.kind == NodeKind::DecltypeExpr || n.kind == NodeKind::RequiresExpr || is_consteval_wrapper(n)) return;
        if (n.kind == NodeKind::CallExpr && n.children.size() == 2 && n.children[0] && n.children[1] && call_is_no_constant(n)) {
            ir::Module::UntypedSite site;
            site.line = static_cast<std::uint32_t>(n.start_loc.line);
            site.column = static_cast<std::uint32_t>(n.start_loc.column);
            site.tu_index = n.tu_index;
            site.fn = fn_;
            site.needs_use_proof = true;
            site.text = "consteval function call could not be evaluated at compile time";
            m_.deferred_error_sites.push_back(std::move(site));
        }
        for (const auto& c : n.children) if (c) read(*c);
    }

    SymbolTable& st_;
    ir::Module& m_;
    const ir::Function* fn_ = nullptr;
    std::unordered_set<const Node*> written_;   // the bodies in the tree of the program
    std::unordered_map<std::string_view, Immediate> lambdas_;   // by the name of the closure's class
};

}  // namespace

void record_immediate_calls_in_instances(const Node& root, SymbolTable& st, ir::Module& module) {
    // Most programs declare no `consteval` function that they could call.
    const auto& all = st.all_decls();
    if (std::none_of(all.begin(), all.end(), [](const auto& d) { return d && d->is_consteval; })) return;
    ImmediateCallsInInstances(st, module, root).run();
}

bool enforce_consteval_calls(Node& n,
                              const SymbolTable& st,
                              ir::Module& module,
                              ir::ConstantEvaluator& backend,
                              Diagnostics& diag) {
    return enforce_consteval_calls_rec(n, st, module, backend, diag,
                                       /*in_template=*/false);
}

// ---- #2605 — floating constant expressions --------------------------------
//
// [temp.arg.nontype]/1: a non-type template argument is a converted
// constant expression; a FLOATING one (`nt<1.0L + 0x1p-60L>`, `nt<-0.5f>`,
// `nt<static_cast<double>(0.5f)>`, `nt<vf>` for a constant `vf`) is
// evaluated here to a value of its TYPE in the target's format of that
// type, through the soft engine (ir/softfloat.h — no host `double`: an x87
// or binary128 value is exact, binary32 / binary64 correctly rounded).
// The type is a builtin's keyword + `long` bit, never a FloatKind alone:
// `_Float32` and `float` share a kind and are two types (#2604).
namespace {

std::optional<target::FloatKind> floating_builtin_kind(KeywordId kw, bool is_long,
                                                       const target::TargetInfo& ti) {
    Node t;
    t.kind = NodeKind::BuiltinType;
    t.keyword_id = kw;
    t.type_modifiers = is_long ? kTypeModLong : 0;
    const auto k = float_kind_of(t, ti);
    if (!k || !ti.has_float(*k) || !ir::soft_supports(ti.float_format(*k))) return std::nullopt;
    return k;
}

// The format an operation of type `k` is evaluated in (C FLT_EVAL_METHOD,
// as the executor's `float_const_value` reads it): i386's x87 keeps
// `float` / `double` in `long double`.
target::FloatFormat eval_format(target::FloatKind k, const target::TargetInfo& ti) {
    if (ti.flt_eval_method == 2
        && (k == target::FloatKind::Float || k == target::FloatKind::Double))
        return ti.float_format(target::FloatKind::LongDouble);
    if (ti.flt_eval_method == 1 && k == target::FloatKind::Float)
        return ti.float_format(target::FloatKind::Double);
    return ti.float_format(k);
}

// `x` rounded to format `to`, reading an x87 source as the target's
// conversion to `to` does.
ir::SoftFloat soft_to(const ir::SoftFloat& x, target::FloatFormat to,
                      const target::TargetInfo& ti) {
    if (x.fmt == to) return x;
    if (ir::soft_params(x.fmt).explicit_lead)
        return ir::soft_convert(x, to, ti.x87_conversion_reading(to));
    return ir::soft_convert(x, to);
}

bool soft_finite(const ir::SoftFloat& x) {
    const ir::SoftParams P = ir::soft_params(x.fmt);
    return (x.se & 0x7fff) != static_cast<unsigned>(2 * P.emax + 1);
}

bool soft_nan(const ir::SoftFloat& x) {
    const ir::SoftUnpacked u = ir::soft_unpack(x, ir::soft_params(x.fmt));
    return u.cls == ir::SoftClass::NaN || u.cls == ir::SoftClass::Invalid;
}

// The value rounded to its TYPE (a cast, an initialised object, the
// argument itself drop any excess precision), back in the evaluation
// format (exact).
FloatConst rounded_to_type(FloatConst c, const target::TargetInfo& ti) {
    const target::FloatFormat sem = ti.float_format(c.kind);
    c.v = soft_to(soft_to(c.v, sem, ti), eval_format(c.kind, ti), ti);
    return c;
}

// An integer or a `bool` in the format `f`, or nullopt.
std::optional<ir::SoftFloat> integral_value_as(const FoldedValue& v, target::FloatFormat f, const target::TargetInfo& ti) {
    if (v.kind == FoldedValue::Bool)
        return ir::soft_from_wide(f, ir::Wide::from_u64(v.bool_val ? 1 : 0), false);
    if (v.kind != FoldedValue::Int) return std::nullopt;
    const bool uns = ity_unsigned(ti, v.ity);
    const ir::SoftFloat x = ir::soft_from_wide(
        f, uns ? ir::Wide::from_u64(static_cast<std::uint64_t>(v.int_val))
               : ir::Wide::from_i64(v.int_val),
        !uns);
    // an integer beyond the format's range (`70000` as a `_Float16`):
    // undefined ([conv.fpint]/2), so not a constant
    if (!soft_finite(x)) return std::nullopt;
    return x;
}

// `v` (floating or integral) converted to the floating builtin
// `type` ([expr.static.cast], [conv.double], [conv.fpint]).
std::optional<FloatConst> float_converted(const FoldedValue& v, const Node& type, const target::TargetInfo& ti) {
    const Node* t = nttp_param_builtin(type);
    if (!t) return std::nullopt;
    const bool is_long = (t->type_modifiers & kTypeModLong) != 0;
    const auto k = floating_builtin_kind(t->keyword_id, is_long, ti);
    if (!k) return std::nullopt;
    FloatConst r;
    r.kw = t->keyword_id;
    r.is_long = is_long;
    r.kind = *k;
    const target::FloatFormat ef = eval_format(*k, ti);
    if (v.kind == FoldedValue::Real) {
        const ir::SoftFloat& f = v.held->real.v;
        r.v = soft_to(soft_to(f, ti.float_format(*k), ti), ef, ti);
        // [expr.pre]/4: a finite value the type cannot represent (a
        // conversion that overflows) is not a constant expression
        if (soft_finite(f) && !soft_finite(r.v)) return std::nullopt;
        return r;
    }
    const auto i = integral_value_as(v, ti.float_format(*k), ti);
    if (!i) return std::nullopt;
    r.v = soft_to(*i, ef, ti);
    return r;
}

std::optional<FloatConst> float_literal(const Node& e, const target::TargetInfo& ti) {
    if (!e.ud_suffix.empty()) return std::nullopt;
    const bool is_long = (e.type_modifiers & kTypeModLong) != 0;
    const auto k = floating_builtin_kind(e.keyword_id, is_long, ti);
    if (!k) return std::nullopt;
    FloatConst r;
    r.kw = e.keyword_id;
    r.is_long = is_long;
    r.kind = *k;
    const target::FloatFormat sem = ti.float_format(*k);
    const target::FloatFormat ef = eval_format(*k, ti);
    if (!e.float_spelling().empty()) {
        // A folded `__builtin_nan` / `__builtin_nans` (#2574) is spelled as
        // the builtin: its NaN is built in the type's own format and then
        // widened to the evaluation format, as the executor reads it.
        bool signaling = false;
        std::string_view payload;
        if (ir::soft_builtin_nan_spelling(e.float_spelling(), signaling, payload)) {
            r.v = soft_to(ir::soft_builtin_nan(sem, payload, signaling), ef, ti);
            return r;
        }
        // read from the spelling in the evaluation format, rounded once
        // (as the executor reads a literal)
        if (!ir::soft_parse(e.float_spelling(), ef, r.v)) return std::nullopt;
        return r;
    }
    ir::SoftFloat s;
    if (e.float_ext()) {
        s.sig = ir::Wide::from_words(e.float_ext_sig(), e.float_ext_sig_hi());
        s.se = e.float_ext_se();
        s.fmt = sem;
    } else {
        std::uint64_t bits = 0;
        std::memcpy(&bits, &e.float_value, sizeof bits);
        s = ir::soft_from_ieee_bits(target::FloatFormat::IEEEDouble,
                                    ir::soft_params(target::FloatFormat::IEEEDouble), bits);
        s = soft_to(s, sem, ti);
    }
    r.v = soft_to(s, ef, ti);
    return r;
}

// The two operands of a built-in binary operator with at least one
// floating operand, both in the evaluation format of their common type
// ([expr.arith.conv]/1.4: the operand of greater conversion rank — a
// floating one over an integral one; of two types of one kind, `_Float32`
// and `float`, the extended one), which `res` names. False when an operand
// is not an arithmetic constant or the ranks are unordered.
bool float_operands(const FoldedValue& left, const FoldedValue& right, const target::TargetInfo& ti,
                    FloatConst& res, ir::SoftFloat& a, ir::SoftFloat& b) {
    const FloatConst* const l = left.kind == FoldedValue::Real ? &left.held->real : nullptr;
    const FloatConst* const r = right.kind == FoldedValue::Real ? &right.held->real : nullptr;
    if (!l && !r) return false;
    if (l && r) {
        const auto k = usual_arithmetic_float_kind(l->kind, r->kind, ti);
        if (!k) return false;
        const FloatConst* pick = nullptr;
        if (l->kind == *k && r->kind == *k) {
            pick = (l->kw == KeywordId::Float || l->kw == KeywordId::Double) ? &*r : &*l;
        } else {
            pick = l->kind == *k ? &*l : &*r;
        }
        res = *pick;
    } else {
        res = l ? *l : *r;
    }
    const target::FloatFormat ef = eval_format(res.kind, ti);
    if (l) a = soft_to(l->v, ef, ti);
    else if (auto i = integral_value_as(left, ef, ti)) a = *i;
    else return false;
    if (r) b = soft_to(r->v, ef, ti);
    else if (auto i = integral_value_as(right, ef, ti)) b = *i;
    else return false;
    return true;
}

// `l op r` for the built-in operators over arithmetic operands at least one of which is floating.
std::optional<FloatConst> float_arithmetic(PunctuatorId punct, const FoldedValue& l, const FoldedValue& r,
                                           const target::TargetInfo& ti) {
    char op = 0;
    switch (punct) {
        case PunctuatorId::Plus:  op = '+'; break;
        case PunctuatorId::Minus: op = '-'; break;
        case PunctuatorId::Star:  op = '*'; break;
        case PunctuatorId::Slash: op = '/'; break;
        default: return std::nullopt;
    }
    FloatConst res;
    ir::SoftFloat a, b;
    if (!float_operands(l, r, ti, res, a, b)) return std::nullopt;
    const target::FloatFormat ef = a.fmt;
    const target::NanRules& nan = ti.nan_rules(ef);
    if (!nan.set()) return std::nullopt;
    // [expr.pre]/4: a result that is not mathematically defined
    // or not representable is not a constant expression
    if (op == '/' && ir::soft_is_zero(b)) return std::nullopt;
    switch (op) {
        case '+': res.v = ir::soft_add(ef, nan, a, b, false); break;
        case '-': res.v = ir::soft_add(ef, nan, a, b, true); break;
        case '*': res.v = ir::soft_mul(ef, nan, a, b); break;
        default:  res.v = ir::soft_div(ef, nan, a, b); break;
    }
    if (soft_finite(a) && soft_finite(b) && !soft_finite(res.v)) return std::nullopt;
    // ... nor is a NaN made from operands that are not (`inf -
    // inf`, `inf * 0`, `inf / inf`); a NaN operand's NaN result
    // is its value (`qn + 1.0`), as g++ folds it
    if (!soft_nan(a) && !soft_nan(b) && soft_nan(res.v)) return std::nullopt;
    return res;
}

FoldedValue float_comparison(PunctuatorId op, const FoldedValue& l, const FoldedValue& r, const target::TargetInfo& ti) {
    FloatConst common;
    ir::SoftFloat a, b;
    if (!float_operands(l, r, ti, common, a, b)) return {};
    const int c = ir::soft_compare(a, b);   // 2: unordered (a NaN)
    switch (op) {
        case PunctuatorId::Less:         return {FoldedValue::Bool, 0, c == -1};
        case PunctuatorId::Greater:      return {FoldedValue::Bool, 0, c == 1};
        case PunctuatorId::LessEqual:    return {FoldedValue::Bool, 0, c == -1 || c == 0};
        case PunctuatorId::GreaterEqual: return {FoldedValue::Bool, 0, c == 1 || c == 0};
        case PunctuatorId::Equal:        return {FoldedValue::Bool, 0, c == 0};
        case PunctuatorId::NotEqual:     return {FoldedValue::Bool, 0, c != 0};
        default:                         return {};
    }
}

FoldedValue real_value(const Node& literal, const target::TargetInfo& ti) {
    try {
        const auto c = float_literal(literal, ti);
        return c ? real_of(*c) : FoldedValue{};
    } catch (const std::exception&) {   // a NaN without the format's rules, a refused reading
        return {};
    }
}

FoldedValue real_converted(const FoldedValue& v, const Node& type, const target::TargetInfo& ti) {
    try {
        const auto c = float_converted(v, type, ti);
        return c ? real_of(*c) : FoldedValue{};
    } catch (const std::exception&) {
        return {};
    }
}

FoldedValue real_operation(PunctuatorId op, const FoldedValue& l, const FoldedValue& r, const target::TargetInfo& ti) {
    try {
        const auto c = float_arithmetic(op, l, r, ti);
        return c ? real_of(*c) : float_comparison(op, l, r, ti);
    } catch (const std::exception&) {
        return {};
    }
}

FoldedValue real_negated(const FoldedValue& v) {
    FloatConst c = v.held->real;
    c.v = ir::soft_neg(c.v);
    return real_of(c);
}

bool real_is_zero(const FoldedValue& v) { return ir::soft_is_zero(v.held->real.v); }

// The value rounded to its type, as an object of that type holds it.
FoldedValue real_rounded(const FoldedValue& v, const target::TargetInfo& ti) {
    try {
        return real_of(rounded_to_type(v.held->real, ti));
    } catch (const std::exception&) {
        return {};
    }
}

// A floating constant converted to the integral builtin `type` ([conv.fpint]/1 truncation; a value the
// type cannot hold is undefined, so not a constant).
FoldedValue real_as_integral(const FoldedValue& v, const Node& type, const target::TargetInfo& ti) {
    try {
        const auto k = int_kind_of(type);
        if (!k || !int_kind_fits_folder(*k, ti)) return {};
        ir::Wide w;
        if (!ir::soft_to_wide(v.held->real.v, true, w)) return {};
        const unsigned bits = int_width(*k, ti);
        if (bits == 0 || bits > 64) return {};
        if (int_is_signed(*k, ti)) {
            const ir::Wide lo = ir::wide_neg(ir::wide_shl(ir::Wide::from_u64(1), bits - 1));
            const ir::Wide hi = ir::Wide::from_u64((std::uint64_t{1} << (bits - 1)) - 1);
            if (ir::wide_slt(w, lo) || ir::wide_slt(hi, w)) return {};
        } else {
            const ir::Wide hi = bits == 64 ? ir::Wide::from_u64(~std::uint64_t{0})
                                           : ir::Wide::from_u64((std::uint64_t{1} << bits) - 1);
            if (w.is_negative() || ir::wide_ult(hi, w)) return {};
        }
        return int_of(ti, w.low_i64(), promoted_ity(ti, type));
    } catch (const std::exception&) {
        return {};
    }
}

// The FloatLit of `c`'s value rounded to its type: what a source literal
// of that type and value carries (binary32 / binary64 in `float_value`
// exactly; a soft format's value stamped as `stamp_float_literal_values`
// stamps one, its exact hexadecimal spelling the executor reads).
NodePtr float_const_literal(const FloatConst& c, const Node& src,
                            const target::TargetInfo& ti) {
    const target::FloatFormat sem = ti.float_format(c.kind);
    const ir::SoftFloat x = soft_to(c.v, sem, ti);
    auto n = std::make_unique<Node>();
    n->kind = NodeKind::FloatLit;
    n->keyword_id = c.kw;
    n->type_modifiers = c.is_long ? kTypeModLong : 0;
    n->start_loc = src.start_loc;
    n->end_loc = src.end_loc;
    if (sem == target::FloatFormat::IEEESingle) {
        const auto b = static_cast<std::uint32_t>(ir::soft_to_ieee(x, sem));
        float f = 0;
        std::memcpy(&f, &b, sizeof f);
        n->float_value = f;
        return n;
    }
    if (sem == target::FloatFormat::IEEEDouble) {
        const std::uint64_t b = ir::soft_to_ieee(x, sem);
        std::memcpy(&n->float_value, &b, sizeof b);
        return n;
    }
    const std::uint64_t d = ir::soft_params(sem).explicit_lead
        ? ir::soft_to_ieee(x, target::FloatFormat::IEEEDouble,
                           ti.x87_conversion_reading(target::FloatFormat::IEEEDouble))
        : ir::soft_to_ieee(x, target::FloatFormat::IEEEDouble);
    std::memcpy(&n->float_value, &d, sizeof d);
    n->set_float_ext(x.sig.lo, x.sig.hi, x.se);
    // The spelling outlives every tree (a literal's spelling is a view
    // into its source buffer; this one has none). Interned by value: a
    // key spelling refolds the argument each time it is asked, and one
    // value is one string however often it is folded (a node-based set
    // never moves its elements).
    static std::unordered_set<std::string> spellings;
    n->set_float_spelling(*spellings.insert(ir::soft_format(x, 'a', -1, ir::kSoftFmtHexPrefix)).first);
    return n;
}

NodePtr real_literal(const FoldedValue& v, const Node& src, const target::TargetInfo& ti) {
    try {
        return float_const_literal(v.held->real, src, ti);
    } catch (const std::exception&) {
        return nullptr;
    }
}

// The floating constant `arg`, an enumerator in it included.
FoldedValue floating_constant(const Node& arg, const target::TargetInfo& ti) {
    EvalCtx ctx(ti);
    ctx.leg = EnumLeg::Any;
    return arg.is_dependent ? FoldedValue{} : eval(arg, 0, ctx);
}

}  // namespace

bool is_floating_nttp_type(const Node& type, const target::TargetInfo& ti) {
    const Node* t = nttp_param_builtin(type);
    return t && floating_builtin_kind(t->keyword_id,
                                      (t->type_modifiers & kTypeModLong) != 0, ti);
}

NodePtr fold_floating_constant(const Node& arg, const target::TargetInfo& ti) {
    const FoldedValue v = floating_constant(arg, ti);
    const FoldedValue rounded = v.kind == FoldedValue::Real ? real_rounded(v, ti) : FoldedValue{};
    return rounded.kind == FoldedValue::Real ? real_literal(rounded, arg, ti) : nullptr;
}

NodePtr fold_floating_constant_as(const Node& arg, const Node& type,
                                  const target::TargetInfo& ti) {
    const FoldedValue v = real_converted(floating_constant(arg, ti), type, ti);
    return v.kind == FoldedValue::Real ? real_literal(v, arg, ti) : nullptr;
}

}  // namespace semantics
