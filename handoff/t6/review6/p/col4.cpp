template<class T> T half(T x) { return x / 2; }
int main() {
  _Float32 a = half((_Float32)3);
  _Float16 q = half((_Float16)3);
  return q == (_Float16)1.5f ? 42 : 1;
}
