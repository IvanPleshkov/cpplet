struct W { int tag; W(_Float32) : tag(1) {} W(double) : tag(2) {} W(_Float64) : tag(3) {} };
int hits = 0;
double& operator+=(double& d, W) { ++hits; return d; }
bool operator<(double, W) { ++hits; return true; }
double operator+(double, W) { ++hits; return -1; }
int main() {
  double d = 1;
  d += 1.0f32;            // built-in double += _Float32: exact vs user-defined conversion
  if (hits != 0 || d != 2) return 50;
  bool b = d < 1.0f32;    // built-in
  if (hits != 0 || b) return 51;
  double e = d + 1.0f64;  // built-in
  if (hits != 0 || e != 3) return 52;
  d += 1.0f64;
  if (hits != 0 || d != 3) return 53;
  return 42;
}
