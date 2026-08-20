// First TU of partial_spec_split_tus (--program, #717): the "traits
// extension" pattern. This TU sees the primary template plus ONE partial
// specialization and one explicit specialization; the .in TU sees the
// same primary plus DIFFERENT ones. All of them are distinct entities per
// [temp.class.spec], so the link merge must key them apart — dedup the
// shared primary, keep every specialization, and diagnose nothing.
template <class T>
struct Tag {
    static int id() { return 0; }
};

template <class T>
struct Tag<T*> {
    static int id() { return 1; }
};

template <>
struct Tag<char> {
    static int id() { return 10; }
};

int from_first_tu() { return Tag<int*>::id() * 100 + Tag<char>::id(); }
