// #1313 — shared by the two-TU alias-template-argument test: an alias
// TEMPLATE (`rm_cv_t`) used as a template ARGUMENT must spell the same
// key in every contract, in every TU, so `Counter<char>` has ONE
// static across the whole program.
#ifndef AUX_1313_ALIAS_TEMPLATE_ARG_H
#define AUX_1313_ALIAS_TEMPLATE_ARG_H

template <class T> struct rm_cv { using type = T; };
template <class T> struct rm_cv<const T> { using type = T; };
template <class T> using rm_cv_t = typename rm_cv<T>::type;

// A second argument with a DEFAULT, so the instance is filed as
// `traits<const char*, void>` and its member alias reaches a key
// through the default-filled spelling.
template <class T, class = void> struct traits {
    using value_type = rm_cv_t<T>;
};
template <class T> struct traits<T*, void> {
    using value_type = rm_cv_t<T>;
};

template <class T>
struct Counter {
    static int count;
    static int bump() { return ++count; }
};
template <class T> int Counter<T>::count = 0;

template <class It>
struct holder {
    using value_type = typename traits<It>::value_type;
    using counted = Counter<value_type>;
    static int run() { return counted::bump(); }
};

#endif
