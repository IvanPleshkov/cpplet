// TU 1 of tests/unit/program/ns_bare_ptr_class_key (#1040). It writes the
// element type BARE from inside `namespace ir`; TU 2 writes the same type
// QUALIFIED as `ir::Variable*`. Both must reach ONE instance key —
// `vector<const ir::Variable*, allocator<const ir::Variable*>>` — or the
// bare TU's `push_back` lowers to a `Placeholder` and traps.
#include <vector>

namespace ir {

struct Variable {
    int id;
};

int tu1_check() {
    static Variable a{7};
    std::vector<const Variable*> v;
    v.push_back(&a);
    if (v.size() != 1) return 60;
    if (v[0]->id != 7) return 61;
    return 0;
}

}  // namespace ir
