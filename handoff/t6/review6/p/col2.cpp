template<class T> int count() { static int n = 0; return ++n; }
int main() {
  count<__float128>();
  return count<_Float128>() == 1 ? 42 : 1;   // g++: 42 (two types, two instances)
}
