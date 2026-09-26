#pragma once
// w1-r2 — a C-style opaque handle: the class is named ONLY through
// elaborated-type-specifiers, one of them in a parameter.
enum HandleMode { Plain, Double };
struct Handle* make_handle(int v);
int handle_value(struct Handle* h);
int handle_add(struct Handle* h, enum HandleMode m);
