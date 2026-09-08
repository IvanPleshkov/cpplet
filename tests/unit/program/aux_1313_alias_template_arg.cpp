// TU 1 of the #1313 two-TU test: this TU names the type ONLY through
// the alias template and through an instance's member alias, never as
// the bare `char`. Both must land on TU 2's `Counter<char>`.
#include "aux_1313_alias_template_arg.h"

int tu1_bump_alias() { return Counter<rm_cv_t<const char>>::bump(); }

int tu1_bump_member() { return holder<const char*>::run(); }
