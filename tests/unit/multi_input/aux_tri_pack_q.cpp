// Input Q of the #291 dump-mode tri-compile harness (see
// tri_pack_closures.in). Its own pack-capture lambda advances the
// closure-name counter between the two runs of P — exactly the state
// the per-Compiler reset must clear. NOT a .in file, so the suite
// never runs it as its own test.

template<class... Ts>
int prod_via_lambda(Ts... vs) {
    auto g = [vs...]() { return (vs * ...); };
    return g();
}

int main() { return prod_via_lambda(2, 3, 4) == 24 ? 0 : 9; }
