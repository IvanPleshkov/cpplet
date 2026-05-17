#pragma once

// C-compatibility header. Per [depr.c.headers], <uchar.h> imports the
// declarations of <cuchar> into the global namespace. Macros from
// <cuchar> are already global.

#include "cuchar"
using namespace std;
