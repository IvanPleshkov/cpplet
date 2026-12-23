#include "aux_local_types_two_tu.h"
static int own() { struct L {}; return id(L{}); }
int other() { return shared() * 10 + own(); }
