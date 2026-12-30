#pragma once

#include "lexer/token.h"

#include <string>
#include <string_view>
#include <vector>

namespace target {
struct TargetInfo;
}

// The functions of GCC and Clang that a program calls without a header and
// without a declaration: `__builtin_popcount`, `__builtin_add_overflow`,
// `__builtin_memcpy`, `__atomic_fetch_add`, `__sync_synchronize`, … ONE table,
// a row per function: its name and its definition, written in C++. So a
// builtin is a constant expression where its body is one, and every backend
// and every target runs it without knowing it. The few that no C++ can say
// (`__builtin_offsetof`, `__builtin_addressof`, `__is_class`, …) are the
// compiler's own; the table has their names alone.

// The definitions of the builtins that `tokens` name, in front of which a
// translation unit starts, or "" when it names none; and the declarations of
// the allocation functions (#2469) when the translation unit needs them.
std::string library_builtin_prelude(const std::vector<Token>& tokens, const target::TargetInfo& ti);

// `__remove_cvref(T)`, a type from a type, is `__remove_cvref<T>` from here on: an alias template of the table, which may
// stand wherever a type may.
void write_type_builtins_as_templates(std::vector<Token>& tokens);

// `__has_builtin(name)`.
bool has_builtin(std::string_view name, const target::TargetInfo& ti);
