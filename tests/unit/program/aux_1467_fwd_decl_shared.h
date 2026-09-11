#pragma once
// #1467 — every TU that includes this header used to contribute its OWN
// copy of each forward declaration below, and `collect_classes` builds
// one `ir::Class` per ClassDecl node, so the SAME program-wide entity
// became N `ir::Class`es. A reference typed by one bound to an object of
// another is "unrelated" to #1409's cross-class refusal.
struct FwdNode;
template <class T> struct FwdBox;
struct FwdBase;

struct FwdNode {
    int n;
};

template <class T> struct FwdBox {
    T v;
};

struct FwdBase {
    int b;
    virtual int kind() { return 1; }
    virtual ~FwdBase() {}
};
