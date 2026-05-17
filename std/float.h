#pragma once

// C-compatibility header. Per [depr.c.headers], <float.h> imports the
// declarations of <cfloat> into the global namespace. Macros from
// <cfloat> are already global.

#include "cfloat"
using namespace std;
