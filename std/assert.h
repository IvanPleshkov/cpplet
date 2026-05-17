#pragma once

// C-compatibility header. Per [depr.c.headers], <assert.h> imports the
// declarations of <cassert> into the global namespace. Macros from
// <cassert> are already global.

#include "cassert"
using namespace std;
