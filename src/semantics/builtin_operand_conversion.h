#pragma once

// #619 / #1685 — THE rule for "which conversion function does a
// BUILT-IN operator take for a CLASS operand" ([over.match.oper]/3,
// [over.built]): the class's conversion to exactly the OTHER operand's
// scalar type if it has one, else its UNIQUE scalar conversion target;
// two distinct targets and no exact match is ambiguous (no pick — a
// wrong pick would be a silent wrong value). Explicit conversion
// functions are candidates only where the caller's policy says so
// ([over.match.conv]/1; `builtin_operand_allows_explicit`).
//
// ONE implementation, two callers: the IR's funnel
// (`Lowerer::pick_builtin_operand_conversion`, over lowered IR types)
// and the type side (`infer_type`'s built-in `<=>` arm, deduce.cpp,
// over AST types). Each supplies only its REPRESENTATION of a target:
// `target_of(c)` is the candidate's scalar target (null when `c` is not
// a viable conversion function to a scalar type — aliases peeled,
// enumerations and pointers included), `same(a, b)` target identity,
// `is_explicit(c)`. The rule itself lives here and nowhere else.

namespace builtin_operand_conversion {

// [over.match.conv]/1 as the #619 funnel applies it to a built-in
// operator's class operand: a contextual conversion (`&&` / `||`)
// admits explicit conversion functions, and nothing else does
// ([over.match.oper]/7, [class.conv.fct]/2) — whatever the other
// operand is (#3032: `p < q` over two classes with only `explicit
// operator bool` and `p < &x` are ill-formed too).
// TEMPORARY (#3038): a `std::nullptr_t` other operand still admits them,
// because a class template's member `operator==(nullptr_t)` /
// `operator<=>(nullptr_t)` is not found reversed for `nullptr == p`, and
// the IR funnel's explicit-bool reading is what answers those today.
// Drop `other_is_nullptr` when #3038 closes.
inline bool allows_explicit(bool contextual, bool other_is_nullptr) {
    return contextual || other_is_nullptr;
}

template <class Target, class Cand>
struct Pick {
    Target target{};
    // Set when suppressing an explicit conversion function is the ONLY
    // reason no target was found (the caller rejects the program).
    const Cand* blocked = nullptr;
};

// `other`: the other operand's scalar target, or a null Target when it
// is not a scalar (a class, or unknown).
template <class Target, class Cand, class Range, class TargetOf,
          class IsExplicit, class Same>
Pick<Target, Cand> pick(const Range& cands, const Target& other,
                        bool allow_explicit, TargetOf target_of,
                        IsExplicit is_explicit, Same same) {
    Pick<Target, Cand> out;
    if (other) {
        for (const auto& c : cands) {
            Target t = target_of(c);
            if (!t) continue;
            if (!allow_explicit && is_explicit(c)) continue;
            if (same(t, other)) {
                out.target = other;
                return out;
            }
        }
    }
    Target only{};
    const Cand* blocked = nullptr;
    for (const auto& c : cands) {
        Target t = target_of(c);
        if (!t) continue;
        if (!allow_explicit && is_explicit(c)) {
            if (!blocked) blocked = &c;
            continue;
        }
        if (!only) { only = t; continue; }
        if (!same(only, t)) {
            out.blocked = blocked;
            return out;
        }
    }
    out.target = only;
    if (!only) out.blocked = blocked;
    return out;
}

} // namespace builtin_operand_conversion
