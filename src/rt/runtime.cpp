// The runtime every generated program links with (docs/design/codegen.md
// §5): C functions over the numeric code and the host services the
// interpreter uses, so both backends compute and print the same digits.
#include "ir/nan_result.h"
#include "ir/softfloat.h"
#include "runtime/default_runtime_host.h"
#include "target/target.h"
#include "text_format.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>
#include <vector>

#if defined(__has_include)
#if __has_include(<unistd.h>)
#include <unistd.h>
#define CPPLET_RT_POSIX 1
#endif
#endif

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
    std::size_t holders;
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

void hold(void* e) { if (e) ++header(e).holders; }
// (its destructor may leave another exception pending)
void let_go(void* e) {
    if (!e || --header(e).holders != 0) return;
    void* const block = header(e).block;
    if (header(e).type->destroy) header(e).type->destroy(e);
    std::free(block);
}

void (*const* g_terminate_handler)() = nullptr;
bool g_terminating = false;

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

}  // namespace

extern "C" {

// The exception a call left pending. Generated code tests it after calls and
// takes it before it calls anything else.
thread_local void* cpl_exc = nullptr;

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
#endif
    const target::Target* t = target::lookup(triple);
    if (!t) end_program(std::string("the runtime does not know the target ") + triple);
    g_target = &t->info;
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

void cpl_at_exit(void (*f)()) { at_exit().push_back(f); }
void cpl_at_thread_exit(void (*f)()) { at_thread_exit().push_back(f); }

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
    if (!g_terminating) {
        g_terminating = true;
        if (g_terminate_handler && *g_terminate_handler) {
            cpl_catch_begin(e);
            (*g_terminate_handler)();
        }
    }
    if (function) end_program("terminate called: noexcept function '" + std::string(function)
                              + "' threw an instance of '" + type + "'");
    end_program("terminate called after throwing an instance of '" + type + "'");
}

// ---- memory and streams ----

void* cpl_allocate(std::size_t size, std::size_t align) {
    void* const p = std::aligned_alloc(align, (size + align - (size == 0 ? 0 : 1)) / align * align);
    if (!p) end_program("operator new: out of memory");
    return p;
}
void cpl_release(void* p) { std::free(p); }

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
void cpl_write_stdout(const char* p, long n) { host().write_stdout(p, n); }
void cpl_write_stderr(const char* p, long n) { host().write_stderr(p, n); }
std::uint32_t cpl_read_stdin_byte() { return static_cast<std::uint32_t>(host().read_stdin_byte()); }

// ---- floating point ----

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
