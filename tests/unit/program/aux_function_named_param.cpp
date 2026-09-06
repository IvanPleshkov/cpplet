// #1192 round 2 — the OTHER translation unit: invokes the callback
// member whose type spells a NAMED parameter (`std::string_view
// message`), the way src/preprocessor's ExpressionEvaluator does.
#include "aux_function_named_param.h"
void run(Callbacks& c) { if (c.report) c.report("xyz"); }
