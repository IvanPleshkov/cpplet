// Concepts and constexpr. Look at the Instantiations tab
// to see which functions the templates turned into.
template <class T>
concept Shape = requires(const T& s) { s.area(); };

struct Square {
    int side;
    constexpr int area() const { return side * side; }
};

struct Rect {
    int w, h;
    constexpr int area() const { return w * h; }
};

template <Shape... Ts>
constexpr int total_area(const Ts&... shapes) {
    return (0 + ... + shapes.area());
}

static_assert(Shape<Square>);
static_assert(!Shape<int>);
static_assert(total_area(Square{4}, Rect{2, 13}) == 42);

int main() {
    return total_area(Square{4}, Rect{2, 13});
}
