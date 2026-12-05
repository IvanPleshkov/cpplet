// #1734 r2 — the MAIN TU of the c_linkage_defaults_two_tu pair:
// declares the C-linkage `q` in namespace `api` with ITS default (40);
// the other TU declares it in `other` with default 1 and defines it in
// `impl`. Each call takes the defaults of the declaration it names
// ([dcl.fct.default]/4), whatever the TU order.
namespace api { extern "C" int q(int x = 40); }
int use_other();

int main() {
    if (api::q() != 40) return 50;      // 50: api's own default
    if (use_other() != 1) return 51;    // 51: other's default, other TU
    if (api::q(2) != 2) return 52;      // 52: explicit argument
    return 42;
}
