#pragma once

// C-compatibility header. Per [depr.c.headers], <time.h> imports the
// declarations of <ctime> into the global namespace. Macros from
// <ctime> are already global.

#include "ctime"
using namespace std;
