// First TU of odr_partial_spec_mismatch (--program, #717): defines the
// SAME partial specialization the .in TU defines, with a different body.
// That is a genuine ODR violation and must be diagnosed — and the
// diagnostic has to name the specialized template, not the last name that
// happens to appear inside the argument list.
template <class T>
struct Box {
    static int size() { return 0; }
};

template <class T>
struct Box<T*> {
    static int size() { return 8; }
};
