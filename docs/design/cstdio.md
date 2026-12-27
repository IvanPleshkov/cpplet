# `<cstdio>`: formatted input and output and C variadic functions

One formatting and one scanning engine in plain C++ in std/cstdio, no algorithm for floating numbers of its own, and nothing about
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
no longer needs a `using namespace std;`. Not covered: positional arguments (`%1$d`).

## Input (std/cstdio, `__cstdio_detail::vscan`)

`vscan(source&, const char* format, va_list)` is the only reader of a scanf format. A `source` is a stream or a string; it
looks one character ahead, and what no conversion takes goes back to the stream as by `ungetc`.

- Conversions: `d i u o x X p`, `a e f g` and their capitals, `c s [set] n %`; `*`, a width, lengths `hh h l ll j z t L`;
  `%lc`, `%ls` and `%l[` for ASCII. An integer saturates at `long` (`long long` with `ll`), as `strtol` does, and is then cut
  to the type; a floating number is collected (at most 1100 characters) and converted by the host's `strtod`.
- What C calls a matching failure and glibc a number is a number: `0x` is 0 for `%x`, `1e+` is 1 for `%f`. 2950 pairs of a
  text and a format give glibc's answer but for `0x.` (glibc: 0). Not covered: `%m`.

`ungetc` keeps up to 32 characters of all files and 8 of stdin. std/__stdio_bytes is what `<cstdio>` and `<iostream>`
share: the bytes of stdin that one of them looked at, and the files that `freopen` puts in the place of stdin, stdout and
stderr. `freopen` of another stream returns another object than its argument.
