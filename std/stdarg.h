#pragma once

// C-compatibility header. Per [depr.c.headers], <stdarg.h> imports the
// declarations of <cstdarg> into the global namespace. Macros from
// <cstdarg> are already global.

#include "cstdarg"
using namespace std;
