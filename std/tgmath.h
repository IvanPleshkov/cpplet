#pragma once

// C-compatibility header. Per [depr.c.headers], <tgmath.h> imports the
// declarations of <ctgmath> into the global namespace. Macros from
// <ctgmath> are already global.

#include "ctgmath"
using namespace std;
