// Shared by the two D7 alias-dedup tests: the type both TUs' aliases
// name, and a template whose instance key is what a duplicate alias
// Declaration drifts (#1018 mechanism 2 / #1024).
#ifndef AUX_D7_ALIAS_SHARED_H
#define AUX_D7_ALIAS_SHARED_H

struct Cell {
    int x;
};

template <class T>
struct Box {
    T v;
    int get() { return v->x; }
};

#endif
