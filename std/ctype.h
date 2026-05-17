#pragma once

// C-compatibility header. Per [depr.c.headers], <ctype.h> imports the
// declarations of <cctype> into the global namespace. Macros from
// <cctype> are already global.

#include "cctype"
using namespace std;
