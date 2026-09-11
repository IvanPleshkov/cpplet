#include "aux_1454_samename_shared.h"
// `tag` SECOND here, FIRST in the other TU: a wrong bind returns a
// wrong VALUE, not just a wrong instance name.
namespace ir { namespace { struct Ctrl { int pad; int tag; }; } }
int aux_tag() { ir::Ctrl c; c.pad = 7; c.tag = 100; return take_tag(c); }
