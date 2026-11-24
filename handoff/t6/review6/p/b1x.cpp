int t1() { _Float32 x = 1; try { throw x; } catch (float) { return 60; } catch (_Float32) { return 1; } return 61; }
int t2() { _Float64 x = 1; try { throw x; } catch (double) { return 62; } catch (...) { return 1; } }
int t3() { float x = 1; try { throw x; } catch (_Float32) { return 63; } catch (...) { return 1; } }
int main() { int r; if ((r = t1()) != 1) return r; if ((r = t2()) != 1) return r; if ((r = t3()) != 1) return r; return 42; }
