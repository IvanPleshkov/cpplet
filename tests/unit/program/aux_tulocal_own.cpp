// Never includes aux_tulocal_hdr.h. Each const / constexpr variable here
// is THIS TU's own internal-linkage entity, so the header's same-named
// ones neither collide with it ("redefinition of 'TL_K'") nor reach it.
const int TL_K = 90;
constexpr int TL_C = 91;
const int TL_A[2] = {92, 93};
struct TlQ { int w; };
const TlQ TL_P{94};
namespace tln { const int TL_N = 95; }
// [basic.link]/3.2's exception: declared `extern` first, the definition
// keeps external linkage — it is the header's TL_E.
extern const int TL_E;
const int TL_E = 12;
const int* tl_own_e() { return &TL_E; }
// A real namespace: the header's `namespace tlz = tlq;` is not declared
// in this TU, so this is neither a re-opening of `tlq` nor ambiguous.
namespace tlz { int z = 96; }
typedef char TlT;
int tl_own() {
    int r = 0;
    if (TL_K != 90) r += 1;
    if (TL_C != 91) r += 2;
    if (TL_A[0] != 92) r += 4;
    if (TL_P.w != 94) r += 8;
    if (tln::TL_N != 95) r += 16;
    if (tlz::z != 96) r += 32;
    if (sizeof(TlT) != 1) r += 64;
    return r;
}
