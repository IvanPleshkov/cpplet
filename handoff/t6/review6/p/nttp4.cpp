template <auto V> auto get() { return V; }
int main() {
  if (sizeof(get<0.5f>()) != 4) return 50;
  if (sizeof(get<0.5>()) != 8) return 51;
  auto x = get<0.5>() / 3;   // double
  if (x != 0.5 / 3) return 52;
  return 42;
}
