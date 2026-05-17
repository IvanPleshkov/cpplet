#pragma once

// C-compatibility header. Per [depr.c.headers], <limits.h> imports the
// declarations of <climits> into the global namespace. Macros from
// <climits> are already global.

#include "climits"
using namespace std;
