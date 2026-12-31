namespace {
struct In { int a = 1; int b = 7; };
struct Out { In in; };
Out go;
In& r = go.in;
In* q = &go.in;
}
int other_file() { r.a = 41; return go.in.a + 1 + q->b - 7; }
