#pragma once
// The words of GNU C++ that stand among the decl-specifiers and declarators of
// the standard language: `__attribute__((…))`, `__restrict`, `register`.
// Most of them say nothing that changes what a program does, and the tokens of
// these leave the program before any rule reads it, so no rule has to expect
// them in every place where GCC takes them. The attributes of the layout
// (`aligned`, `packed`, …) stay (specifier_order.h brings them to the front of
// their declaration), and one that changes the meaning and that cpplet does not
// know (`vector_size`, `mode`, `constructor`, …) is an error.

#include "parser/ast.h"

#include <cstddef>
#include <vector>

class Diagnostics;

// Runs on the flat tokens, before anything else reads them.
void drop_words_without_meaning(std::vector<NodePtr>& tokens, Diagnostics* diagnostics);

// Is `n` worth a question to the two functions below? Nearly no token is, and every one is looked at.
inline bool may_begin_attribute(const Node& n) {
    return n.kind == NodeKind::TokenId ? n.text.size() > 2 && n.text[0] == '_' && n.text[1] == '_' && n.text[2] == 'a'
                                       : n.kind == NodeKind::TokenPunct && n.punct_id == PunctuatorId::LeftBracket;
}
// The index behind the `__attribute__((…))` that starts at `k`; `k` when none does.
std::size_t behind_gnu_attribute(const std::vector<NodePtr>& tokens, std::size_t k);
// The same for `[[…]]`.
std::size_t behind_standard_attribute(const std::vector<NodePtr>& tokens, std::size_t k);

// Does the attribute in `[from, to)`, one of both kinds, name one of the layout?
bool names_layout_attribute(const std::vector<NodePtr>& tokens, std::size_t from, std::size_t to);
