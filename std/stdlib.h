#pragma once

// C-compatibility header. Per [depr.c.headers], <stdlib.h> imports the
// declarations of <cstdlib> into the global namespace. Macros from
// <cstdlib> are already global.

#include "cstdlib"
using namespace std;
