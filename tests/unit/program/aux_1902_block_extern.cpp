// TU 1 of the #1902 two-TU test: defines `g_1902` and reads `h_1902`,
// which the main TU defines, through a block-scope `extern`.
int g_1902 = 40;
int bump_1902() { extern int g_1902; g_1902 += 1; return g_1902; }
int read_h_1902() { extern int h_1902; return h_1902; }
