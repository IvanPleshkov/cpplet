// #1786 — declarations shared by explicit_instantiation_other_tu.in and
// aux_1786_explicit_instantiation.cpp. Only the DECLARATIONS live here;
// the definitions and their explicit instantiations are in the aux TU.
template <class T> T tw(T v);
template <class T> T sq(T v);
