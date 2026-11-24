template<class T> T twice(T x) { return x + x; }
int main() {
  _Float16 h = twice((_Float16)1.5f);
  _Float128 q = twice(0x1.0000000000000000000000000001p0f128);
  return (q == 0x2.0000000000000000000000000002p0f128 && h == 3) ? 42 : 1;
}
