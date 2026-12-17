// #2548 — shared by enum_identity_two_tu.in and aux_2548_enum_identity.cpp.
enum E2548 : unsigned { A2548 = 1, B2548 = 2 };
enum class C2548 : int { X = 1, Y = 2 };
void thr2548(E2548 e);
E2548& pick2548(E2548& e);
int use2548(const unsigned& r, E2548& e);
void thrc2548();
