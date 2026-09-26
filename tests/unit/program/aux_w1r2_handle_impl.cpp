// w1-r2 — the definitions of the opaque handle; the other TU sees only
// the elaborated declarations of aux_w1r2_handle.h.
#include "aux_w1r2_handle.h"
struct Handle { int v; };
Handle* make_handle(int v) { static Handle h{0}; h.v = v; return &h; }
int handle_value(Handle* h) { return h->v; }
int handle_add(Handle* h, HandleMode m) { return m == Double ? 2 * h->v : h->v; }
