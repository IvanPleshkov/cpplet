#pragma once

// C-compatibility header. Per [depr.c.headers], <complex.h> imports the
// declarations of <ccomplex> into the global namespace. Macros from
// <ccomplex> are already global.

#include "ccomplex"
using namespace std;
