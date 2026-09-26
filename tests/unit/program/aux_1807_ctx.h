#pragma once
// Spelled exactly like TU1's own `A` member below: the enclosing class
// is part of the identity, so this stays ONE type in both TUs.
struct B { struct { int x; } m; int y; };
int tu2_b(B& b);
int tu2_own();
