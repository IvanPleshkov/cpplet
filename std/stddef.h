#pragma once

// C-compatibility header ([support.c.headers]): the names of <cstddef> in the global namespace, and no other name of
// `std`. `std::byte` stays there ([support.c.headers.other]/1).

#include "cstddef"
using std::size_t; using std::ptrdiff_t; using std::nullptr_t; using std::max_align_t;
