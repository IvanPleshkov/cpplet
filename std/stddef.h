#pragma once

// C-compatibility header. Per [depr.c.headers], <stddef.h> imports the
// declarations of <cstddef> into the global namespace. Macros from
// <cstddef> are already global.

#include "cstddef"
using namespace std;
