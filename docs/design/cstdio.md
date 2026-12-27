# `<cstdio>`: formatted output and C variadic functions

One formatting engine in plain C++ in std/cstdio, no algorithm for floating numbers of its own, and nothing about
`printf` in either backend. Issues: #2197 (the printf family), #2561 (`va_start` and `va_arg`).

## Variadic functions (src/ir/c_varargs.cpp, std/cstdarg)

Neither backend had them: arguments for `...` were evaluated and dropped, `va_start` was an unresolved call. The Tree IR
decides, so both backends get it for nothing:

- The caller stores the arguments for `...`, after the default argument promotions, one after the other into a local array
  and passes its address. The callee has a last parameter `void* __va_area` for it. Every argument takes whole slots: 16
  bytes where `long double` is 16, else 8. The layouts of the ABIs' register save areas are not modelled: no variadic call
  crosses the boundary to foreign code.
- `va_start` reads that parameter through the one builtin `__cpplet_va_area()`. `va_list`, `va_arg`, `va_copy` and `va_end`
  are plain C++ in std/cstdarg. `va_list` has the type of the target's ABI (24, 4 and 32 bytes on x86_64, i386 and aarch64;
  an array on x86_64, so it decays when it is passed), and holds one address.
- Only functions that read their `...`, and variadic ones a pointer or a vtable reaches, get the parameter. A detection
  idiom's `test(...)` costs nothing. A class object that is not trivially copyable is refused, as g++ and clang++ do.
- Not covered: a call through an object that converts to a pointer to a variadic function; a `co_await` that suspends
  inside an argument for `...` works only as far as its value is a temporary of the frame.

## The engine (std/cstdio, `__cstdio_detail`)

`vformat(sink&, const char* format, va_list)` is the only reader of a format string and the only user of `va_arg`. All
eight functions are one-liners over it. A `sink` is a stream, through a buffer of 256 bytes (so an ordinary `printf` is one
write of the host, in order with what `std::cout` writes), or the first `room` places of an array; it counts what it was
given, which is what `snprintf` returns.

- Conversions: `d i u o x X b B c s p n %`, `f F e E g G a A`; flags `- + space # 0` (and `'`, without effect in the "C"
  locale); width and precision, as `*` too; lengths `hh h l ll j z t L`; `%lc` and `%ls` for ASCII (another character is
  EILSEQ, as in glibc's "C" locale).
- Floating conversions call `__cpplet_format_double` / `__cpplet_format_long_double`: the correctly rounded engine behind
  `<charconv>`, `<format>` and `<ostream>`. The library only adds the padding.
- What C leaves undefined or to the implementation is glibc's choice: `(null)`, `(nil)`, `0x…` for `%p`, an unknown
  conversion is copied, a format that ends inside a conversion is an error (-1).

The names are in `std` and, by using-declarations, in the global namespace (as in every implementation), so `<stdio.h>`
no longer needs a `using namespace std;`. Not covered: positional arguments (`%1$d`), `freopen`.
