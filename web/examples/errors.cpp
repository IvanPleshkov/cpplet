// Compile-time diagnostics: this program is rejected, so nothing runs.
struct Point { int x, y; };

int norm(const Point& p) {
    p.x = 0;
    return p.x * p.x + p.y * p.y;
}

int main() {
    Point p{3, 4};
    return norm(p);
}
