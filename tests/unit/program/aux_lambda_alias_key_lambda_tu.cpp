// TU A for the `lambda_alias_key*` program tests (#1027): the lambda
// whose DECLARED return type is `std::vector<NP>`. This is the TU that
// used to mint the decoy instance key.
#include "aux_lambda_alias_key_shared.h"

int g_live = 0;
int g_made = 0;

std::vector<NP> make_n(std::size_t c) {
    auto f = [](std::size_t k) -> std::vector<NP> {
        std::vector<NP> out;
        for (std::size_t i = 0; i < k; ++i) {
            out.push_back(std::make_unique<N>(static_cast<int>(i) + 1));
        }
        return out;
    };
    return f(c);
}
