// #951 — TU 1 of a two-TU `--program` run. It exists for two reasons:
// a merge only happens with more than one TU, and only a merge stamps
// a NON-ZERO `tu_index`; and being FIRST in argv makes this file the
// driver's primary input, i.e. `Module::source_file_path`. The trap
// fires in TU 2, so a reporter that reached for that field instead of
// resolving the node's own `tu_index` would name this file and be
// wrong in a way a single-TU test can never expose.
int zero_seed() { return 0; }
