#include "aux_1807_ctx.h"
#if defined(__ILP32__)  // #2300 T7e stage 4: an 8-byte member (`long` is 4 bytes on i386)
static struct { long long w; } own;
#elif defined(__LP64__)
static struct { long w; } own;
#else
#error "no expectation for this target's data model (#2300 T6)"
#endif
enum {} ee;
int tu2_b(B& b) { auto c = b.m; return c.x + b.y; }
int tu2_own() { own.w = 5; return (int)own.w + (int)sizeof(own) * 10; }
