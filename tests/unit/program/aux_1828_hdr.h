// #1828 — included by BOTH TUs of static_unnamed_class_var_tu_local: one
// TU-local object per TU (the same unnamed type spelled twice).
static struct { int h; } hsv1828;
static enum { HA1828 = 3, HB1828 } hev1828;
