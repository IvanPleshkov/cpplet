#pragma once

struct Node;
class Diagnostics;

// What the parser left between the declarations of a class, of a namespace or of the file: `int v }` without a `;`, a
// second `}`, or a declaration that no rule of the parser takes.  Such a member was dropped without a word, and a
// call went to the function of the base instead (`int f() const & override` was one until wave d30).
//
// Not said beside other errors, and not where only words in front of a whole declaration are left, nor of a stray `;`,
// `friend X<T>;` and `asm("");`.
void validate_unparsed(Diagnostics& diag, const Node& root);
