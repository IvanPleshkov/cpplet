#pragma once

// C-compatibility header. Per [depr.c.headers], <inttypes.h> imports the
// declarations of <cinttypes> into the global namespace. Macros from
// <cinttypes> are already global.

#include "cinttypes"
using namespace std;
