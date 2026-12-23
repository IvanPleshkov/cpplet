#include "aux_fn_decl_shared.h"
// Internal overloads beside the header's: both sets are candidates here.
static int f_shared(int) { return 1; }
static int g_shared(int) { return 5; }
int other() {
    if (f_shared(1) != 1) return 1;
    if (f_shared(1L) != 2) return 2;
    if (f_shared(1L, 4) != 7) return 3;
    if (g_shared(1L) != 4) return 4;
    if (g_shared(1) != 5) return 5;
    return 0;
}
