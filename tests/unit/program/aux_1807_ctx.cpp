#include "aux_1807_ctx.h"
#if defined(__i386__)  // #2300 T7e stage 4: an 8-byte member (`long` is 4 bytes on i386)
static struct { long long w; } own;
#else
static struct { long w; } own;
#endif
enum {} ee;
int tu2_b(B& b) { auto c = b.m; return c.x + b.y; }
int tu2_own() { own.w = 5; return (int)own.w + (int)sizeof(own) * 10; }
