// set=('int', 'bool') arg=double var
int f(int) { return 10; }
int f(bool) { return 11; }
int main() {
  double x = 1;
  return f(x);
}
