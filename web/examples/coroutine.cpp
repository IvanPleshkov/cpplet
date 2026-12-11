// A generator written from scratch on C++20 coroutines.
#include <coroutine>
#include <iostream>

struct Generator {
    struct promise_type {
        int value = 0;
        Generator get_return_object() {
            return Generator{std::coroutine_handle<promise_type>::from_promise(*this)};
        }
        std::suspend_always initial_suspend() { return {}; }
        std::suspend_always final_suspend() noexcept { return {}; }
        std::suspend_always yield_value(int v) { value = v; return {}; }
        void return_void() {}
        void unhandled_exception() {}
    };

    std::coroutine_handle<promise_type> handle;

    explicit Generator(std::coroutine_handle<promise_type> h) : handle(h) {}
    Generator(Generator&& other) : handle(other.handle) { other.handle = nullptr; }
    ~Generator() { if (handle) handle.destroy(); }

    bool next() { handle.resume(); return !handle.done(); }
    int value() const { return handle.promise().value; }
};

Generator fibonacci(int limit) {
    int a = 0, b = 1;
    while (a < limit) {
        co_yield a;
        int sum = a + b;
        a = b;
        b = sum;
    }
}

int main() {
    Generator g = fibonacci(100);
    while (g.next()) std::cout << g.value() << ' ';
    std::cout << '\n';
}
