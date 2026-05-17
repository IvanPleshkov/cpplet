#pragma once

// C-compatibility header. Per [depr.c.headers], <stdbool.h> imports the
// declarations of <cstdbool> into the global namespace. Macros from
// <cstdbool> are already global.

#include "cstdbool"
using namespace std;
