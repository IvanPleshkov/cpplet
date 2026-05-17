#pragma once

// C-compatibility header. Per [depr.c.headers], <fenv.h> imports the
// declarations of <cfenv> into the global namespace. Macros from
// <cfenv> are already global.

#include "cfenv"
using namespace std;
