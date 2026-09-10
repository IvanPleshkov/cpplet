#pragma once
template <class U> struct alloc { U u; int tag; };

template <class Alloc>
struct traits {
    static int plain(Alloc& a) { return a.tag; }
    template <class T>
    static int one(Alloc& a, T p) { return a.tag + static_cast<int>(p); }
};

int aux_use();
