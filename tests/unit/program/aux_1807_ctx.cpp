#include "aux_1807_ctx.h"
static struct { long w; } own;
enum {} ee;
int tu2_b(B& b) { auto c = b.m; return c.x + b.y; }
int tu2_own() { own.w = 5; return (int)own.w + (int)sizeof(own) * 10; }
