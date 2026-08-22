// Shared header for the #844 --program test. The exact idiom
// src/parser/driver.h uses: a class that FORWARD-declares a nested
// helper and takes it by reference, with the nested class's body
// living out-of-line in one implementation TU
// (`struct TreeRewriter::BlockScanCtx { … };`, driver.cpp). Every TU
// that includes this header sees `R::Ctx` as an incomplete type; only
// the TU carrying the out-of-line definition may use its members.
struct R {
    struct Ctx;
    int f(Ctx& c);
    int seed;
};

int tu1_via_ctx(int v);
