// Shared header of program/anon_ns_class_template_arg_key (#1026). Both
// TUs instantiate `Vec<Tok>` from THIS one primary template, each with
// its own unnamed-namespace `Tok`.
template <class T> struct Vec {
    T d[2];
    T& operator[](int i) { return d[i]; }
};
int side();
