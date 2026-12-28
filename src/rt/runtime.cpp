// The runtime every generated program links with (docs/design/codegen.md
// §5): C functions over the numeric code and the host services the
// interpreter uses, so both backends compute and print the same digits.
#include "ir/nan_result.h"
#include "ir/softfloat.h"
#include "ir/softmath.h"
#include "runtime/default_runtime_host.h"
#include "target/target.h"
#include "text_format.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#if defined(__has_include)
#if __has_include(<unistd.h>)
#include <sys/resource.h>
#include <unistd.h>
#define CPPLET_RT_POSIX 1
#endif
#endif

extern "C" {
extern thread_local void* cpl_exc;
[[noreturn]] void cpl_exc_terminate(void* e, const char* function);
}

namespace {

const target::TargetInfo* g_target = nullptr;

DefaultRuntimeHost& host() {
    static DefaultRuntimeHost h;
    return h;
}

// What the runner that started the program wants to know: that `main` was
// entered, and why the program was ended (`NativeRunner`). Without a runner
// the reason goes to stderr.
int g_report_fd = -1;

// Destructors of static objects, run last first after `main` returns.
std::mutex g_at_exit;
std::vector<void (*)()>& at_exit() {
    static std::vector<void (*)()> v;
    return v;
}
std::vector<void (*)()>& at_thread_exit() {
    static thread_local std::vector<void (*)()> v;
    return v;
}
void run_all(std::vector<void (*)()>& v) {
    while (!v.empty()) {   // one may register another
        void (*const f)() = v.back();
        v.pop_back();
        f();
        if (void* const e = cpl_exc) {   // a function of `std::atexit` threw
            cpl_exc = nullptr;
            cpl_exc_terminate(e, nullptr);
        }
    }
}

bool report(const std::string& line) {
#ifdef CPPLET_RT_POSIX
    if (g_report_fd < 0) return false;
    std::size_t done = 0;
    while (done < line.size()) {
        const ssize_t n = ::write(g_report_fd, line.data() + done, line.size() - done);
        if (n <= 0) return false;
        done += static_cast<std::size_t>(n);
    }
    return true;
#else
    (void)line;
    return false;
#endif
}

[[noreturn]] void end_program(const std::string& why) {
    std::fflush(stdout);
    if (!report("trap " + why) && !why.empty()) std::fprintf(stderr, "cpplet: %s\n", why.c_str());
    std::fflush(stderr);
    std::_Exit(1);
}

// The object `typeid` yields, as src/lir/build_poly.cpp (`rtti`) lays it
// out: `std::type_info`, then the direct bases of a class.
struct Rtti {
    struct Base {
        const Rtti* type;
        std::intptr_t offset;    // of a virtual base: where, from the
                                 // address point, the vtable holds it
        std::uintptr_t flags;    // 1 public, 2 virtual
    };
    const void* vptr;
    const char* name;
    std::uintptr_t base_count;
    const Base* bases() const { return reinterpret_cast<const Base*>(this + 1); }
};

const char* base_at(const char* object, const Rtti::Base& b) {
    if ((b.flags & 2) == 0) return object + b.offset;
    const char* vptr;
    std::memcpy(&vptr, object, sizeof vptr);
    std::intptr_t offset;
    std::memcpy(&offset, vptr + b.offset, sizeof offset);
    return object + offset;
}

// Is the `want` at `where` a public base of the `type` at `object`?
bool has_public_base(const char* object, const Rtti* type, const char* where, const Rtti* want) {
    if (type == want && object == where) return true;
    for (std::uintptr_t i = 0; i < type->base_count; ++i) {
        const Rtti::Base& b = type->bases()[i];
        if ((b.flags & 1) != 0 && has_public_base(base_at(object, b), b.type, where, want)) return true;
    }
    return false;
}

// The `target` subobjects of an object: distinct ones of a class have
// distinct addresses.
struct CastSearch {
    const char* source;
    const Rtti* source_type;
    const Rtti* target;
    const char* down = nullptr;   // one the source is a public base of
    const char* any = nullptr;    // one
    bool many_down = false, many = false, any_public = false;

    void visit(const char* object, const Rtti* type, bool is_public) {
        if (type == target) {
            many = many || (any && any != object);
            any = object;
            any_public = any_public || is_public;
            if (has_public_base(object, type, source, source_type)) {
                many_down = many_down || (down && down != object);
                down = object;
            }
        }
        for (std::uintptr_t i = 0; i < type->base_count; ++i) {
            const Rtti::Base& b = type->bases()[i];
            visit(base_at(object, b), b.type, is_public && (b.flags & 1) != 0);
        }
    }
};

// ---- exceptions ----
//
// An exception is the address of its object; the header is in front of it.
// It is held by the unwinding in progress or the handler that caught it, by
// every active handler that rethrew it, and by every `exception_ptr`.

// What a `throw` says of its object (src/lir/build_exception.cpp).
struct ExcType {
    const char* name;
    void (*destroy)(void*);     // null: nothing to do
};
// One type a handler catches.
struct ExcMatch {
    enum : std::uintptr_t { Pointer = 1, VirtualBase = 2, Null = 4 };
    const ExcType* type;        // null: the end of the table
    std::uintptr_t how;         // Pointer: the thrown pointer is converted,
                                // else a base of the object is bound; Null:
                                // the handler's null value
    std::intptr_t vbase;        // where the vtable holds the offset of the
                                // virtual base on the way
    std::intptr_t rest;         // bytes on from there
};
struct ExcHeader {
    const ExcType* type;
    void* block;                // the allocation
    std::atomic<std::size_t> holders;
};
ExcHeader& header(void* exception) { return static_cast<ExcHeader*>(exception)[-1]; }

struct ThreadExceptions {
    std::vector<void*> active;  // the exceptions being handled, the last
                                // handler entered last
    unsigned uncaught = 0;
};
ThreadExceptions& exceptions() {
    static thread_local ThreadExceptions t;
    return t;
}

void hold(void* e) { if (e) header(e).holders.fetch_add(1, std::memory_order_relaxed); }
// (its destructor may leave another exception pending)
void let_go(void* e) {
    if (!e || header(e).holders.fetch_sub(1, std::memory_order_acq_rel) != 1) return;
    void* const block = header(e).block;
    if (header(e).type->destroy) header(e).type->destroy(e);
    std::free(block);
}

void (*const* g_terminate_handler)() = nullptr;
std::atomic<bool> g_terminating{false};

// ---- threads ----

// Threads waiting at an address, the first to wait first. A waiter compares
// the object under the lock a wake takes, so none is missed.
struct Waiter {
    const void* at;
    Waiter* next = nullptr;
    bool woken = false;
    std::condition_variable wake{};
};
struct WaitQueue {
    std::mutex lock;
    Waiter* first;
    Waiter** find(const Waiter* w) {   // the link to it; null: the last one
        Waiter** l = &first;
        while (*l != w) l = &(*l)->next;
        return l;
    }
};
constexpr std::size_t kQueues = 64;
std::size_t queue_of(const void* p) { return (reinterpret_cast<std::uintptr_t>(p) >> 4) % kQueues; }
// Neither is initialised nor destroyed when the program runs: a detached
// thread may outlive the static objects.
WaitQueue g_wait_queues[kQueues];
std::mutex g_atomic_locks[kQueues];
WaitQueue& wait_queue(const void* p) { return g_wait_queues[queue_of(p)]; }
std::mutex& atomic_lock(const void* p) { return g_atomic_locks[queue_of(p)]; }

template <class T>
bool holds(const void* p, const void* old) {
    T v;
    std::memcpy(&v, old, sizeof v);
    return __atomic_load_n(static_cast<const T*>(p), __ATOMIC_ACQUIRE) == v;
}
bool holds(const void* p, const void* old, std::size_t n) {
    switch (n) {
        case 1: return holds<std::uint8_t>(p, old);
        case 2: return holds<std::uint16_t>(p, old);
        case 4: return holds<std::uint32_t>(p, old);
        case 8: return holds<std::uint64_t>(p, old);
        default: break;
    }
    const std::lock_guard<std::mutex> l(atomic_lock(p));
    return std::memcmp(p, old, n) == 0;
}

struct Threads {
    std::mutex lock;
    std::vector<std::thread> all;   // [id - 1]
};
Threads* g_threads = nullptr;       // never destroyed
std::vector<const void*>& guards_held() {   // statics this thread initialises
    static thread_local std::vector<const void*> v;
    return v;
}
thread_local int t_id = 0;          // the program's first thread is 0


struct Soft { std::uint64_t lo, hi; };

target::FloatFormat format_of(int n) {
    static const target::FloatFormat formats[] = {
        target::FloatFormat::IEEEHalf, target::FloatFormat::BFloat16, target::FloatFormat::IEEESingle,
        target::FloatFormat::IEEEDouble, target::FloatFormat::X87DoubleExtended, target::FloatFormat::IEEEQuad};
    return formats[n];
}

bool is_host_format(target::FloatFormat f) {
    return f == target::FloatFormat::IEEESingle || f == target::FloatFormat::IEEEDouble;
}

ir::SoftFloat decode(target::FloatFormat f, Soft v) {
    if (f == target::FloatFormat::X87DoubleExtended) {
        ir::SoftFloat x;
        x.fmt = f;
        x.sig = ir::Wide::from_u64(v.lo);
        x.se = static_cast<std::uint16_t>(v.hi);
        return x;
    }
    return ir::soft_from_ieee_wide(f, ir::soft_params(f), ir::Wide::from_words(v.lo, v.hi));
}

Soft encode(const ir::SoftFloat& x) {
    const ir::Wide w = x.fmt == target::FloatFormat::X87DoubleExtended
                           ? ir::soft_x87_bits(x) : ir::soft_ieee_wide(x, ir::soft_params(x.fmt));
    return {w.lo, w.hi};
}

ir::SoftParams host_params(target::FloatFormat f) {
    return f == target::FloatFormat::IEEESingle ? ir::soft_binary32_params() : ir::soft_binary64_params();
}

// Characters and buffers cross as (address, count).
std::string_view view(const char* p, std::int64_t n) {
    return p && n > 0 ? std::string_view(p, static_cast<std::size_t>(n)) : std::string_view();
}
std::int64_t room(const char* buf, std::int64_t cap) { return buf && cap > 0 ? cap : 0; }
void* some(void* handle, const char* what) {
    if (!handle) end_program(std::string("a null ") + what + " handle");
    return handle;
}

ir::SoftFloat soft(float v) {
    std::uint32_t bits;
    std::memcpy(&bits, &v, sizeof bits);
    return ir::soft_from_ieee(target::FloatFormat::IEEESingle, bits, host_params(target::FloatFormat::IEEESingle),
                              target::FloatFormat::IEEESingle);
}
ir::SoftFloat soft(double v) {
    std::uint64_t bits;
    std::memcpy(&bits, &v, sizeof bits);
    return ir::soft_from_ieee(target::FloatFormat::IEEEDouble, bits, host_params(target::FloatFormat::IEEEDouble),
                              target::FloatFormat::IEEEDouble);
}
template <class F, class Bits>
F machine(const ir::SoftFloat& x) {
    const Bits bits = static_cast<Bits>(ir::soft_ieee_wide(x, ir::soft_params(x.fmt)).lo);
    F v;
    std::memcpy(&v, &bits, sizeof v);
    return v;
}

ir::SoftMathResult math(int op, const ir::SoftFloat& a, const ir::SoftFloat& b, const ir::SoftFloat& c, std::int64_t n) {
    ir::SoftMathResult r;
    if (!ir::soft_math(op, a, b, c, n, g_target->nan_rules(a.fmt), r)) end_program("an unknown <cmath> operation");
    return r;
}

std::int64_t format_float(const ir::SoftFloat& v, int conv, int prec, int flags, char* out, std::int64_t cap) {
    const std::string s = ir::soft_format(v, static_cast<char>(conv), prec, static_cast<unsigned>(flags));
    const auto n = static_cast<std::int64_t>(s.size());
    if (const std::int64_t k = std::min(n, room(out, cap)); k > 0) std::memcpy(out, s.data(), static_cast<std::size_t>(k));
    return n;
}

}  // namespace

extern "C" {

// The exception a call left pending. Generated code tests it after calls and
// takes it before it calls anything else.
thread_local void* cpl_exc = nullptr;
static thread_local void* coro_next = nullptr;

void* cpl_allocate(std::size_t size, std::size_t align);

[[noreturn]] void cpl_trap(const char* text) { end_program(text); }

[[noreturn]] void cpl_trap_range(double value, const char* type) {
    end_program("floating value " + text_format::general(value) + " is out of the range of a " + type
                + " integer ([conv.fpint]/1: undefined behaviour)");
}

[[noreturn]] void cpl_terminate() { end_program(""); }

int cpl_start(int argc, char** argv, const char* triple, void (*init)(), int (*entry)(int, char**),
              void (*const* terminate_handler)()) {
    g_terminate_handler = terminate_handler;
#ifdef CPPLET_RT_POSIX
    if (const char* v = std::getenv("CPPLET_REPORT_FD")) {
        g_report_fd = std::atoi(v);
        ::unsetenv("CPPLET_REPORT_FD");   // not the program's business
    }
    // Every temporary of a function has its own place in the generated C's
    // frame, so a deep recursion needs more stack than a C++ compiler's
    // program does. The first thread's stack grows up to the limit of now.
    constexpr rlim_t kStack = rlim_t{64} << 20;
    if (rlimit l; ::getrlimit(RLIMIT_STACK, &l) == 0 && l.rlim_cur != RLIM_INFINITY && l.rlim_cur < kStack
        && (l.rlim_max == RLIM_INFINITY || l.rlim_max >= kStack)) {
        l.rlim_cur = kStack;
        ::setrlimit(RLIMIT_STACK, &l);
    }
#endif
    const target::Target* t = target::lookup(triple);
    if (!t) end_program(std::string("the runtime does not know the target ") + triple);
    g_target = &t->info;
    g_threads = new Threads;
    init();
    report("main\n");
    host().report_entered_main();
    const int rc = entry(argc, argv);
    run_all(at_thread_exit());
    run_all(at_exit());
    std::fflush(stdout);
    std::fflush(stderr);
    return rc & 0xff;
}

void cpl_at_exit(void (*f)()) {
    const std::lock_guard<std::mutex> l(g_at_exit);
    at_exit().push_back(f);
}
void cpl_at_thread_exit(void (*f)()) { at_thread_exit().push_back(f); }
// std/cstdlib: `how` 0 is `std::exit`, 1 `std::_Exit`, 2 `std::abort`.
void cpl_exit(int status, int how) {
    if (how == 2) end_program("std::abort called");
    if (how == 0) {
        run_all(at_thread_exit());
        run_all(at_exit());
    }
    std::fflush(stdout);
    std::fflush(stderr);
    std::_Exit(status & 0xff);
}

// ---- exceptions ----

void* cpl_exc_allocate(std::size_t size, std::size_t align, const ExcType* type) {
    align = align < alignof(std::max_align_t) ? alignof(std::max_align_t) : align;
    const std::size_t front = (sizeof(ExcHeader) + align - 1) / align * align;
    char* const block = static_cast<char*>(cpl_allocate(front + size, align));
    void* const e = block + front;
    ::new (static_cast<void*>(&header(e))) ExcHeader{type, block, 1};
    return e;
}
// (its initialisation threw)
void cpl_exc_free(void* e) { std::free(header(e).block); }
void cpl_exc_throw(void*) { ++exceptions().uncaught; }

// What the handler with this table binds of `e`, or null: it does not catch
// it. `value` is storage for a converted pointer; its null value is there.
void* cpl_exc_match(void* e, const ExcMatch* m, void* value) {
    while (m->type && m->type != header(e).type) ++m;
    if (!m->type) return nullptr;
    if (m->how & ExcMatch::Null) return value;
    char* object = static_cast<char*>(e);
    if (m->how & ExcMatch::Pointer) std::memcpy(&object, e, sizeof object);
    if (object) {
        if (m->how & ExcMatch::VirtualBase) {
            const char* vptr;
            std::memcpy(&vptr, object, sizeof vptr);
            std::intptr_t offset;
            std::memcpy(&offset, vptr + m->vbase, sizeof offset);
            object += offset;
        }
        object += m->rest;
    }
    if (!(m->how & ExcMatch::Pointer)) return object;
    std::memcpy(value, &object, sizeof object);
    return value;
}

void cpl_catch_begin(void* e) {
    exceptions().active.push_back(e);
    --exceptions().uncaught;
}
void cpl_catch_end() {
    void* const e = exceptions().active.back();
    exceptions().active.pop_back();
    let_go(e);
}

// The coroutine this thread resumes next.
void cpl_coro_transfer(void* handle) { coro_next = handle; }
void* cpl_coro_next() {
    void* const h = coro_next;
    coro_next = nullptr;
    return h;
}

// `throw;`
void* cpl_exc_rethrow() {
    if (exceptions().active.empty()) end_program("`throw;` outside an active exception handler");
    void* const e = exceptions().active.back();
    hold(e);
    ++exceptions().uncaught;
    return e;
}

// [propagation]: an `exception_ptr` holds the exception's address, 0 for
// none.
long cpl_exc_current() {
    void* const e = exceptions().active.empty() ? nullptr : exceptions().active.back();
    hold(e);
    return reinterpret_cast<long>(e);
}
void* cpl_exc_rethrow_handle(long handle) {
    if (handle == 0) end_program("rethrow_exception on a null exception_ptr");
    void* const e = reinterpret_cast<void*>(handle);
    hold(e);
    ++exceptions().uncaught;
    return e;
}
void cpl_exc_addref(long handle) { hold(reinterpret_cast<void*>(handle)); }
void cpl_exc_release(long handle) { let_go(reinterpret_cast<void*>(handle)); }
unsigned cpl_exc_uncaught() { return exceptions().uncaught; }

// [except.terminate]: `e` found no handler, or left a function that is
// `noexcept` (`function`). The program's terminate handler runs first, with
// `e` as the exception being handled.
[[noreturn]] void cpl_exc_terminate(void* e, const char* function) {
    const std::string type = header(e).type->name;
    if (!g_terminating.exchange(true)) {
        if (g_terminate_handler && *g_terminate_handler) {
            cpl_catch_begin(e);
            (*g_terminate_handler)();
        }
    }
    if (function) end_program("terminate called: noexcept function '" + std::string(function)
                              + "' threw an instance of '" + type + "'");
    end_program("terminate called after throwing an instance of '" + type + "'");
}

// ---- threads ----

void cpl_atomic_lock(const void* p) { atomic_lock(p).lock(); }
void cpl_atomic_unlock(const void* p) { atomic_lock(p).unlock(); }

// std/__atomic_ops `__cpplet_wait`.
void cpl_wait(const void* p, const void* old, std::size_t n, std::int64_t nanoseconds, int* timed_out) {
    WaitQueue& q = wait_queue(p);
    Waiter w{p};
    bool in_time = true;
    {
        std::unique_lock<std::mutex> l(q.lock);
        if (holds(p, old, n)) {
            *q.find(nullptr) = &w;
            const auto woken = [&] { return w.woken; };
            using Clock = std::chrono::steady_clock;
            const Clock::time_point now = Clock::now();
            // (a time past the clock's end is no limit)
            if (nanoseconds < 0 || std::chrono::nanoseconds(nanoseconds) > Clock::time_point::max() - now)
                w.wake.wait(l, woken);
            else
                in_time = w.wake.wait_until(l, now + std::chrono::nanoseconds(nanoseconds), woken);
            if (!w.woken) *q.find(&w) = w.next;
        }
    }
    if (timed_out) *timed_out = !in_time;
}
void cpl_wake(const void* p, int all) {
    WaitQueue& q = wait_queue(p);
    const std::lock_guard<std::mutex> l(q.lock);
    for (Waiter** l = &q.first; *l;) {
        Waiter* const w = *l;
        if (w->at != p) { l = &w->next; continue; }
        *l = w->next;
        w->woken = true;
        w->wake.notify_one();
        if (!all) return;
    }
}

void cpl_guard_entered(const void* p) { guards_held().push_back(p); }
void cpl_guard_left(const void*) { guards_held().pop_back(); }   // they nest
void cpl_guard_wait(const void* p, std::uint8_t old) {
    const std::vector<const void*>& held = guards_held();
    if (std::find(held.begin(), held.end(), p) != held.end())
        end_program("a static variable's initialization reaches its own declaration ([stmt.dcl]/3: undefined behaviour)");
    cpl_wait(p, &old, 1, -1, nullptr);
}

int cpl_thread_spawn(void (*f)(void*), void* arg) {
    Threads& t = *g_threads;
    const std::lock_guard<std::mutex> l(t.lock);
    const int id = static_cast<int>(t.all.size()) + 1;
    try {
        t.all.emplace_back([f, arg, id] {
            t_id = id;
            f(arg);
            if (void* const e = cpl_exc) {
                cpl_exc = nullptr;
                cpl_exc_terminate(e, nullptr);
            }
            run_all(at_thread_exit());
        });
    } catch (const std::system_error&) {
        return -1;
    }
    return id;
}
static std::thread take_thread(int id) {
    std::thread t;
    Threads& all = *g_threads;
    const std::lock_guard<std::mutex> l(all.lock);
    if (id >= 1 && static_cast<std::size_t>(id) <= all.all.size()) t.swap(all.all[static_cast<std::size_t>(id) - 1]);
    return t;
}
void cpl_thread_join(int id) {
    std::thread t = take_thread(id);
    if (t.joinable()) t.join();
}
void cpl_thread_detach(int id) {
    std::thread t = take_thread(id);
    if (t.joinable()) t.detach();
}
void cpl_thread_yield() { std::this_thread::yield(); }
int cpl_thread_current() { return t_id; }
int cpl_thread_concurrency() { return static_cast<int>(std::thread::hardware_concurrency()); }
// Nanoseconds: of a clock that never goes back, or since the Unix epoch.
std::int64_t cpl_clock_now(int of_the_day) {
    const auto count = [](auto t) {
        return static_cast<std::int64_t>(std::chrono::nanoseconds(t.time_since_epoch()).count());
    };
    return of_the_day ? count(std::chrono::system_clock::now()) : count(std::chrono::steady_clock::now());
}

// ---- memory and streams ----

void* cpl_allocate(std::size_t size, std::size_t align) {
    void* const p = std::aligned_alloc(align, (size + align - (size == 0 ? 0 : 1)) / align * align);
    if (!p) end_program("operator new: out of memory");
    return p;
}
void cpl_release(void* p) { std::free(p); }
// `align` 0: what `std::malloc` gives.
void* cpl_malloc(std::size_t size, std::size_t align) {
    return align == 0 ? std::malloc(size) : std::aligned_alloc(align, size);
}
void* cpl_realloc(void* p, std::size_t size) { return std::realloc(p, size); }

// [expr.dynamic.cast]/8: `object`, a `source` whose vptr is `vptr`,
// converted to the `target` it is a part of, or null.
const void* cpl_dynamic_cast(const char* object, const char* vptr, const Rtti* source, const Rtti* target) {
    std::intptr_t to_top;
    const Rtti* type;
    std::memcpy(&to_top, vptr - 2 * sizeof(void*), sizeof to_top);
    std::memcpy(&type, vptr - sizeof(void*), sizeof type);
    const char* const top = object + to_top;
    CastSearch s{object, source, target};
    s.visit(top, type, true);
    if (s.down && !s.many_down) return s.down;
    return s.any && !s.many && s.any_public && has_public_base(top, type, object, source) ? s.any : nullptr;
}

void cpl_memcpy(void* to, const void* from, std::size_t n) { std::memmove(to, from, n); }
void cpl_memmove(void* to, const void* from, std::size_t n) { std::memmove(to, from, n); }
void cpl_memset(void* to, std::uint32_t c, std::size_t n) { std::memset(to, static_cast<int>(c & 0xff), n); }
void cpl_write_stdout(const char* p, std::int64_t n) { host().write_stdout(p, n); }
void cpl_write_stderr(const char* p, std::int64_t n) { host().write_stderr(p, n); }
std::uint32_t cpl_read_stdin_byte() { return static_cast<std::uint32_t>(host().read_stdin_byte()); }

// ---- the host ----

std::int64_t cpl_time_now() { return host().time_now(); }
std::int64_t cpl_env_get(const char* name, std::int64_t n, char* buf, std::int64_t cap) {
    return host().env_get(view(name, n), buf, room(buf, cap));
}
int cpl_fs_exists(const char* p, std::int64_t n) { return host().fs_exists(view(p, n)); }
int cpl_fs_file_type(const char* p, std::int64_t n) { return host().fs_file_type(view(p, n)); }
std::int64_t cpl_fs_file_size(const char* p, std::int64_t n) { return host().fs_file_size(view(p, n)); }
std::int64_t cpl_fs_last_write_time(const char* p, std::int64_t n) { return host().fs_last_write_time(view(p, n)); }
int cpl_fs_create_directory(const char* p, std::int64_t n) { return host().fs_create_directory(view(p, n)); }
int cpl_fs_create_directories(const char* p, std::int64_t n) { return host().fs_create_directories(view(p, n)); }
std::int64_t cpl_fs_remove(const char* p, std::int64_t n) { return host().fs_remove(view(p, n)); }
std::int64_t cpl_fs_remove_all(const char* p, std::int64_t n) { return host().fs_remove_all(view(p, n)); }
int cpl_fs_rename(const char* from, std::int64_t n, const char* to, std::int64_t m) {
    return host().fs_rename(view(from, n), view(to, m));
}
int cpl_fs_copy_file(const char* from, std::int64_t n, const char* to, std::int64_t m, int options) {
    return host().fs_copy_file(view(from, n), view(to, m), options);
}
std::int64_t cpl_fs_current_path_get(char* buf, std::int64_t cap) { return host().fs_current_path_get(buf, room(buf, cap)); }
int cpl_fs_current_path_set(const char* p, std::int64_t n) { return host().fs_current_path_set(view(p, n)); }
std::int64_t cpl_fs_canonical(const char* p, std::int64_t n, char* buf, std::int64_t cap) {
    return host().fs_canonical(view(p, n), buf, room(buf, cap));
}
std::int64_t cpl_fs_inspect(const char* p, std::int64_t n, int what) { return host().fs_inspect(view(p, n), what); }
std::int64_t cpl_fs_perform(int what, const char* p, std::int64_t n, const char* q, std::int64_t m, std::int64_t value) {
    return host().fs_perform(what, view(p, n), view(q, m), value);
}
std::int64_t cpl_fs_read_symlink(const char* p, std::int64_t n, char* buf, std::int64_t cap) {
    return host().fs_read_symlink(view(p, n), buf, room(buf, cap));
}
std::int64_t cpl_fs_absolute(const char* p, std::int64_t n, char* buf, std::int64_t cap) {
    return host().fs_absolute(view(p, n), buf, room(buf, cap));
}
void* cpl_fs_dir_open(const char* p, std::int64_t n) { return host().fs_dir_open(view(p, n)); }
std::int64_t cpl_fs_dir_next(void* dir, char* buf, std::int64_t cap) {
    const std::int64_t n = host().fs_dir_next(some(dir, "directory"), buf, room(buf, cap));
    return n < 0 ? 0 : n;
}
void cpl_fs_dir_close(void* dir) { host().fs_dir_close(some(dir, "directory")); }
void* cpl_file_open(const char* p, std::int64_t n, int mode) { return host().file_open(view(p, n), mode); }
void cpl_file_close(void* f) { host().file_close(some(f, "file")); }
std::int64_t cpl_file_read(void* f, char* buf, std::int64_t cap) { return host().file_read(some(f, "file"), buf, room(buf, cap)); }
std::int64_t cpl_file_write(void* f, const char* p, std::int64_t n) {
    return host().file_write(some(f, "file"), p, n < 0 ? 0 : n);
}
std::int64_t cpl_file_seek(void* f, std::int64_t offset, int whence) { return host().file_seek(some(f, "file"), offset, whence); }
std::int64_t cpl_file_tell(void* f) { return host().file_tell(some(f, "file")); }
int cpl_file_eof(void* f) { return host().file_eof(some(f, "file")); }
void cpl_file_flush(void* f) { host().file_flush(some(f, "file")); }

// ---- floating point: text and <cmath> ----

double cpl_parse_double(const char* p, std::int64_t n, int kind, std::int64_t* result) {
    std::int64_t consumed = 0;
    int range_error = 0;
    const double v = host().parse_double(p, n < 0 ? 0 : n, kind, &consumed, &range_error);
    result[0] = consumed;
    result[1] = range_error;
    return v;
}
// What the C library takes for a number, rounded once to `format`.
Soft cpl_parse_soft(const char* p, std::int64_t n, std::int64_t* result, int format) {
    const target::FloatFormat f = format_of(format);
    std::int64_t consumed = 0;
    int range_error = 0;
    host().parse_double(p, n < 0 ? 0 : n, 1, &consumed, &range_error);
    ir::SoftFloat x = ir::soft_from_wide(f, ir::Wide::from_u64(0), false);
    ir::SoftFlags flags;
    if (consumed > 0) {
        if (!ir::soft_parse(view(p, consumed), f, x, &flags)) end_program("a number the C library alone can read");
        range_error = flags.overflow || (flags.tiny && flags.inexact);
    }
    result[0] = consumed;
    result[1] = range_error;
    return encode(x);
}

std::int64_t cpl_format_f32(float v, int conv, int prec, int flags, char* out, std::int64_t cap) {
    return format_float(soft(v), conv, prec, flags, out, cap);
}
std::int64_t cpl_format_f64(double v, int conv, int prec, int flags, char* out, std::int64_t cap) {
    return format_float(soft(v), conv, prec, flags, out, cap);
}
std::int64_t cpl_format_soft(Soft v, int conv, int prec, int flags, char* out, std::int64_t cap, int format) {
    return format_float(decode(format_of(format), v), conv, prec, flags, out, cap);
}

float cpl_math_f32(int op, float a, float b, float c, std::int64_t n) {
    return machine<float, std::uint32_t>(math(op, soft(a), soft(b), soft(c), n).f);
}
double cpl_math_f64(int op, double a, double b, double c, std::int64_t n) {
    return machine<double, std::uint64_t>(math(op, soft(a), soft(b), soft(c), n).f);
}
Soft cpl_math_soft(int op, Soft a, Soft b, Soft c, std::int64_t n, int format) {
    const target::FloatFormat f = format_of(format);
    return encode(math(op, decode(f, a), decode(f, b), decode(f, c), n).f);
}
std::int64_t cpl_math_i_f32(int op, float a, float b, std::int64_t n) { return math(op, soft(a), soft(b), soft(a), n).i; }
std::int64_t cpl_math_i_f64(int op, double a, double b, std::int64_t n) { return math(op, soft(a), soft(b), soft(a), n).i; }
std::int64_t cpl_math_i_soft(int op, Soft a, Soft b, std::int64_t n, int format) {
    const target::FloatFormat f = format_of(format);
    return math(op, decode(f, a), decode(f, b), decode(f, a), n).i;
}

// ---- floating point: arithmetic ----

std::uint32_t cpl_nan_f32(std::uint32_t a, std::uint32_t b, std::uint32_t r) {
    return ir::target_nan_bits<std::uint32_t, 23>(g_target->nan_rules(target::FloatFormat::IEEESingle), a, b, r);
}
std::uint64_t cpl_nan_f64(std::uint64_t a, std::uint64_t b, std::uint64_t r) {
    return ir::target_nan_bits<std::uint64_t, 52>(g_target->nan_rules(target::FloatFormat::IEEEDouble), a, b, r);
}

// op: 0 add, 1 subtract, 2 multiply, 3 divide, 4 negate a
Soft cpl_soft_arith(int op, int format, Soft a, Soft b) {
    const target::FloatFormat f = format_of(format);
    const target::NanRules& rules = g_target->nan_rules(f);
    const ir::SoftFloat x = decode(f, a);
    if (op == 4) return encode(ir::soft_neg(x));
    const ir::SoftFloat y = decode(f, b);
    switch (op) {
        case 0: return encode(ir::soft_add(f, rules, x, y, false));
        case 1: return encode(ir::soft_add(f, rules, x, y, true));
        case 2: return encode(ir::soft_mul(f, rules, x, y));
        default: return encode(ir::soft_div(f, rules, x, y));
    }
}

// 1 less, 2 equal, 4 greater, 8 unordered
int cpl_soft_compare(int format, Soft a, Soft b) {
    const target::FloatFormat f = format_of(format);
    switch (ir::soft_compare(decode(f, a), decode(f, b))) {
        case -1: return 1;
        case 0: return 2;
        case 1: return 4;
        default: return 8;
    }
}

Soft cpl_soft_convert(int from, int to, Soft a) {
    const target::FloatFormat f = format_of(from), t = format_of(to);
    if (is_host_format(f)) return encode(ir::soft_from_ieee(t, a.lo, host_params(f), f));
    const ir::SoftFloat x = decode(f, a);
    if (is_host_format(t)) return {ir::soft_to_ieee(x, t, g_target->x87_conversion_reading(t)), 0};
    return encode(ir::soft_convert(x, t, g_target->x87_conversion_reading(t)));
}

Soft cpl_soft_from_int(int to, Soft bits, int is_signed) {
    return encode(ir::soft_from_wide(format_of(to), ir::Wide::from_words(bits.lo, bits.hi), is_signed != 0));
}

Soft cpl_soft_to_int(int from, Soft a, int bits, int is_signed) {
    const target::FloatFormat f = format_of(from);
    const ir::SoftFloat x = decode(f, a);
    ir::Wide w;
    if (!ir::soft_to_wide(x, is_signed != 0, w)
        || ir::wide_wrap(w, static_cast<unsigned>(bits), is_signed != 0) != w) {
        double d = 0;
        const std::uint64_t u = ir::soft_to_ieee(x, target::FloatFormat::IEEEDouble, ir::X87Reading::Unit);
        std::memcpy(&d, &u, sizeof d);
        cpl_trap_range(d, is_signed ? "signed" : "unsigned");
    }
    return {w.lo, w.hi};
}

}  // extern "C"
