struct H { operator _Float16() const { return 1.5f16; } };
struct Q { operator _Float128() const { return 1 + 0x1p-100f128; } };
struct T32 { operator _Float32() const { return 0.25f32; } };
struct L { operator long double() const { return 1 + 0x1p-60L; } };
int main() {
  H h; Q q; T32 t; L l;
  double a = h + 1.0;       if (a != 2.5) return 50;
  auto b = h * h;           if (sizeof(b) != 2 || b != 2.25f16) return 51;
  auto c = -h;              if (sizeof(c) != 2) return 52;
  if (!(h < 2)) return 53;
  _Float128 r = (q - 1) * 0x1p100f128;   if (r != 1) return 54;
  auto s = q + 1.0;   if (sizeof(s) != 16 || s - 2 != 0x1p-100f128) return 55;
  _Float128 u = q; if (u - 1 != 0x1p-100f128) return 56;
  auto v = t + t;  if (v != 0.5f32) return 57;
  long double w = (l - 1) * 0x1p60L; if (w != 1) return 58;
  auto x = q * 1; if (x - 1 != 0x1p-100f128) return 59;
  return 42;
}
