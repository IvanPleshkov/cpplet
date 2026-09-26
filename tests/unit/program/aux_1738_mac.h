#define ANON(T, n) static struct { T v; } n;
#define MKE(n, B) static enum : B {} n;
int tu2_cfg();
int tu2_mac();
