#pragma once

// C-compatibility header. Per [depr.c.headers], <string.h> imports the
// declarations of <cstring> into the global namespace. Macros from
// <cstring> are already global.

#include "cstring"
using namespace std;
