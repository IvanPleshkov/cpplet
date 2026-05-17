#pragma once

// C-compatibility header. Per [depr.c.headers], <setjmp.h> imports the
// declarations of <csetjmp> into the global namespace. Macros from
// <csetjmp> are already global.

#include "csetjmp"
using namespace std;
