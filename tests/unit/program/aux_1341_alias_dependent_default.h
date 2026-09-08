// Shared header for alias_template_dependent_default_two_tu (#1341).
#ifndef AUX_1341_ALIAS_DEPENDENT_DEFAULT_H
#define AUX_1341_ALIAS_DEPENDENT_DEFAULT_H

template <class T, class U> struct pick_first { using type = T; };

// The alias template whose second parameter carries a DEPENDENT default.
template <class T, class U = T>
using first_t = typename pick_first<T, U>::type;

template <class X> struct Counter {
    static int n;
    static int bump() { return ++n; }
};
template <class X> int Counter<X>::n = 0;

#endif
