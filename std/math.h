#pragma once

// C-compatibility header. Per [depr.c.headers], <math.h> imports the
// declarations of <cmath> into the global namespace. Macros from
// <cmath> are already global.

#include "cmath"
using namespace std;
