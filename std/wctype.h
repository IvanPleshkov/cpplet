#pragma once

// C-compatibility header. Per [depr.c.headers], <wctype.h> imports the
// declarations of <cwctype> into the global namespace. Macros from
// <cwctype> are already global.

#include "cwctype"
using namespace std;
