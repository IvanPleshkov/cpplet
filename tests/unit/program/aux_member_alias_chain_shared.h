// Shared by member_alias_chain_two_tu.in and
// aux_member_alias_chain.cpp (#1204).
#pragma once

template <class T> struct MB;
template <class T> struct MA {
    using z = T*;
    using x = typename MB<T>::y;   // MA -> MB -> MA
};
template <class T> struct MB { using y = typename MA<T>::z; };

template <class T> struct ChainBox {
    T v;
    static int n;
};
template <class T> int ChainBox<T>::n = 0;
