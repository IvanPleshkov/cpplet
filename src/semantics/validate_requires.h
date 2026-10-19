#pragma once

struct Node;
class Diagnostics;

// #1517: a trailing requires-clause may only declare a templated function.
// Inspect parsed declarations before lambda hoisting so lexical template
// ancestry is intact. This is a structural rule, independent of instantiation
// or execution; unsupported parser shapes are left to the parser.
void validate_requires_placement(const Node& root, Diagnostics& diagnostics);
