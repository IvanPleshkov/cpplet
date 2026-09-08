// TU 1 of member_alias_chain_two_tu (#1204): it spells the chained
// member alias, the other TU spells the peeled type. One instance.
#include "aux_member_alias_chain_shared.h"

int tu1_set() {
    ChainBox<typename MA<int>::x>::n = 7;
    return ChainBox<typename MA<int>::x>::n;
}
