// set=('int', 'bool') arg=unsigned var
int f(int) { return 10; }
int f(bool) { return 11; }
int main() {
  unsigned x = 1;
  return f(x);
}
