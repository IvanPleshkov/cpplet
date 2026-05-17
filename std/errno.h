#pragma once

// C-compatibility header. Per [depr.c.headers], <errno.h> imports the
// declarations of <cerrno> into the global namespace. Macros from
// <cerrno> are already global.

#include "cerrno"
using namespace std;
