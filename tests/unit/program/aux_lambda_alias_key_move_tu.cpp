// TU B for the `lambda_alias_key*` program tests (#1027): the
// range-for that MOVES every element out. Resolved against the decoy
// instance, `c` typed as `(Reference ?)`, `std::move(c)` stayed
// `move<auto&>` and `push_back` received a bitwise image of the
// `unique_ptr` — the source vector then freed the same blocks again.
#include "aux_lambda_alias_key_shared.h"

std::vector<NP> move_all(std::vector<NP>& in) {
    std::vector<NP> out;
    for (auto& c : in) {
        out.push_back(std::move(c));
    }
    return out;
}
