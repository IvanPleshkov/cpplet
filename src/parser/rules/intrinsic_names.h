#pragma once

#include <string_view>

namespace rules {

// A compiler intrinsic (`__is_*` / `__has_*` / `__builtin_*` /
// `__reference_*` / `__underlying_type` / `__make_integer_seq` /
// `__enum_values_fit` / `__variant_fun_index`) takes
// TYPE arguments in a call silhouette. That shape is unreachable for a
// user-written call, so it is the one place where a pure type-id may
// sit in an argument slot — and an intrinsic's name followed by `(` is
// always that call, never a declarator or a function type's return
// type (#2873).
inline bool is_intrinsic_callee_name(std::string_view s) {
    auto has_prefix = [s](std::string_view p) {
        return s.size() > p.size() && s.compare(0, p.size(), p) == 0;
    };
    return has_prefix("__is_") || has_prefix("__has_")
        || has_prefix("__builtin_") || has_prefix("__reference_")
        || s == "__underlying_type" || s == "__make_integer_seq"
        || s == "__type_pack_element" || s == "__enum_values_fit"
        || s == "__variant_fun_index";
}

}  // namespace rules
