// Never includes aux_tulocal_typedef.h: its `TlTd` names THIS TU's class
// (a typedef-name has no linkage, so the header's is another TU's). Not
// an unnamed class: that one would take `TlTd` as its name for linkage
// purposes ([dcl.typedef]/9) and clash with the header's.
struct TlOwn { int w; };
typedef TlOwn TlTd;
int tl_td_own() {
    TlTd t{9};
    return t.w;  // 9
}
