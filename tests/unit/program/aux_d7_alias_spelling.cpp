// TU 1 of the D7 measurement (dups.md item 7): the SAME type under the
// SAME alias name, spelled differently from TU 2's `::Cell *`.
// merge_program's Opaque bucket compares the two declarations
// TEXTUALLY, so the two spellings key differently and both survive the
// merge; scope_builder's #1024 structural dedup then refuses to
// coalesce them because they belong to different TUs (#798).
#include "aux_d7_alias_shared.h"

using PC = Cell*;

int tu1_get() {
    Cell c;
    c.x = 7;
    Box<PC> b;
    b.v = &c;
    return b.get();
}
