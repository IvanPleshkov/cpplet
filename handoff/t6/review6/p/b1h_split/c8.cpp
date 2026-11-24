struct H { operator _Float16() const { return 1.5f16; } };
struct Q { operator _Float128() const { return 1 + 0x1p-100f128; } };
struct T32 { operator _Float32() const { return 0.25f32; } };
struct L { operator long double() const { return 1 + 0x1p-60L; } };
int main() { H h; Q q; T32 t; L l;
_Float128 s = q + 1.0;   if (s - 2 != 0x1p-100f128) return 55;
return 42; }
