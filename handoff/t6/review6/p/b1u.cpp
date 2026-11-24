int t1() { try { throw 1.0f32; } catch (float) { return 60; } catch (_Float32) { return 1; } return 61; }
int t2() { try { throw 1.0f64; } catch (double) { return 64; } catch (...) { return 1; } }
#ifdef __aarch64__
int t3() { try { throw 1.0L; } catch (_Float128) { return 65; } catch (...) { return 1; } }
#else
int t3() { return 1; }
#endif
int main() { int r; if ((r = t1()) != 1) return r; if ((r = t2()) != 1) return r; if ((r = t3()) != 1) return r; return 42; }
