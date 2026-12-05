// #1786 — the defining TU: each template is defined here (one with its
// parameter renamed, which still declares the same template) and
// explicitly instantiated ([temp.explicit]).
#include "aux_1786_explicit_instantiation.h"

template <class U> U tw(U v) { return v + v; }
template int tw<int>(int);

template <class T> T sq(T v) { return v * v; }
template long sq<long>(long);
