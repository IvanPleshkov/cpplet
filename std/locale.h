#pragma once

// C-compatibility header. Per [depr.c.headers], <locale.h> imports the
// declarations of <clocale> into the global namespace. Macros from
// <clocale> are already global.

#include "clocale"
using namespace std;
