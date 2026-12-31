#pragma once

// C-compatibility header ([support.c.headers]): the names of <cstdlib> in the global namespace, and no other name of
// `std`. std/cstdlib puts the others there itself.

#include "cstdlib"
using std::abs; using std::div;
