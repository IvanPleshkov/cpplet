template<class T> T half(T x) { return x / 2; }
int main() {
  _Float32 a = half((_Float32)3);
  _Float128 q = half((_Float128)0x1.0000000000000000000000000001p0f128);
  return q == 0x0.80000000000000000000000000008p0f128 ? 42 : 1;
}
