#pragma once

// C-compatibility header. Per [depr.c.headers], <signal.h> imports the
// declarations of <csignal> into the global namespace. Macros from
// <csignal> are already global.

#include "csignal"
using namespace std;
