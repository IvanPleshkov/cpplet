struct B { virtual int f(float) { return 1; } virtual int g(double) { return 3; } virtual ~B() {} };
struct D : B { int f(_Float32) { return 2; } int g(_Float64) { return 4; } };
int t1() { try { throw 1.0f32; } catch (float) { return 60; } catch (_Float32) { return 1; } return 61; }
int t2() { try { throw 1.0f; } catch (_Float32) { return 62; } catch (float) { return 1; } return 63; }
int t3() { try { throw 1.0f64; } catch (double) { return 64; } catch (...) { return 1; } }
int t4() { try { throw (long double)1; } catch (_Float128) { return 65; } catch (...) { return 1; } }
int main() {
  D d; B& b = d;
  if (b.f(1.0f) != 1) return 50;
  if (b.g(1.0) != 3) return 51;
  if (d.f(1.0f32) != 2) return 52;
  int r;
  if ((r = t1()) != 1) return r;
  if ((r = t2()) != 1) return r;
  if ((r = t3()) != 1) return r;
  if ((r = t4()) != 1) return r;
  return 42;
}
