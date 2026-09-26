// #1738 — an unnamed class a macro configures: each TU that includes
// this header defines its OWN type, with its own layout.
static struct { FIELD } VAR;
