#pragma once

// C-compatibility header. Per [depr.c.headers], <stdalign.h> imports the
// declarations of <cstdalign> into the global namespace. Macros from
// <cstdalign> are already global.

#include "cstdalign"
using namespace std;
