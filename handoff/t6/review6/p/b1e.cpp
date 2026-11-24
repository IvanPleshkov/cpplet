int f(float) { return 1; }
int f(_Float32) { return 4; }
int g(double) { return 2; }
int g(_Float64) { return 5; }
int main() {
  _Float32 a = 1.5f32; float c = 1; _Float64 b = 2;
  if (f(a) != 4) return 50;
  if (f(-a) != 4) return 51;
  if (f(a + c) != 4) return 52;
  if (f(a * 2) != 4) return 53;
  if (g(b + 1.0) != 5) return 54;
  if (g(b + c) != 5) return 55;
  if (f(true ? a : c) != 4) return 56;
  return 42;
}
