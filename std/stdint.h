#pragma once

// C-compatibility header. Per [depr.c.headers], <stdint.h> imports the
// declarations of <cstdint> into the global namespace. Macros from
// <cstdint> are already global.

#include "cstdint"
using namespace std;
