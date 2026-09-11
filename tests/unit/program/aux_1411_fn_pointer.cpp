// TU 1 of `fn_pointer_defined_other_tu` (#1411): takes the address of a
// function this TU only DECLARES. After the merge the program holds
// this declaration plus TU 2's declaration and definition — three
// candidates for one entity — and the decayed pointer used to lower to
// a Placeholder ("ambiguous or unresolved name: fp") that trapped.
int fp(int);

int tu1_takes_pointer() {
    int (*p)(int) = &fp;
    return p(41);
}
