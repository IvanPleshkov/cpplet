#pragma once

// C-compatibility header. Per [depr.c.headers], <wchar.h> imports the
// declarations of <cwchar> into the global namespace. Macros from
// <cwchar> are already global.

#include "cwchar"
using namespace std;
