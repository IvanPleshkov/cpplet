// https://en.cppreference.com/w/cpp/standard_library/module/std.compat
// The C++23 named module `std.compat` — re-exports `std` plus puts C-library
// names in the global namespace for compatibility with legacy code.

module;

#include "cassert"
#include "cctype"
#include "cerrno"
#include "cfenv"
#include "cfloat"
#include "cinttypes"
#include "climits"
#include "clocale"
#include "math.h"
#include "csetjmp"
#include "csignal"
#include "cstdarg"
#include "stddef.h"
#include "cstdint"
#include "cstdio"
#include "stdlib.h"
#include "cstring"
#include "ctime"
#include "cuchar"
#include "cwchar"
#include "cwctype"

export module std.compat;

// Re-export all of std
export import std;

// Export C-library names in the global namespace.
// In the real spec, every C-library name is also exported in the global
// namespace by std.compat.
export {
    using ::size_t;
    using ::ptrdiff_t;
    using ::nullptr_t;
    using ::max_align_t;

    // <cstdio>
    using ::FILE; using ::fpos_t;
    using ::fopen; using ::freopen; using ::fclose; using ::fflush;
    using ::setbuf; using ::setvbuf;
    using ::fread; using ::fwrite;
    using ::fgetc; using ::getc; using ::fgets; using ::fputc; using ::putc; using ::fputs;
    using ::getchar; using ::putchar; using ::puts; using ::ungetc;
    using ::scanf; using ::fscanf; using ::sscanf;
    using ::vscanf; using ::vfscanf; using ::vsscanf;
    using ::printf; using ::fprintf; using ::sprintf; using ::snprintf;
    using ::vprintf; using ::vfprintf; using ::vsprintf; using ::vsnprintf;
    using ::ftell; using ::fgetpos; using ::fseek; using ::fsetpos;
    using ::rewind; using ::clearerr; using ::feof; using ::ferror;
    using ::perror; using ::remove; using ::rename; using ::tmpfile; using ::tmpnam;

    // <cstdlib>
    using ::abort; using ::exit; using ::_Exit; using ::quick_exit;
    using ::atexit; using ::at_quick_exit; using ::getenv; using ::system;
    using ::malloc; using ::calloc; using ::realloc; using ::free; using ::aligned_alloc;
    using ::atof; using ::atoi; using ::atol; using ::atoll;
    using ::strtod; using ::strtof; using ::strtold;
    using ::strtol; using ::strtoll; using ::strtoul; using ::strtoull;
    using ::rand; using ::srand;
    using ::bsearch; using ::qsort;
    using ::abs; using ::labs; using ::llabs;
    using ::div; using ::ldiv; using ::lldiv;
    using ::div_t; using ::ldiv_t; using ::lldiv_t;
    using ::mblen; using ::mbtowc; using ::wctomb; using ::mbstowcs; using ::wcstombs;

    // <cstring>
    using ::memcpy; using ::memmove; using ::strcpy; using ::strncpy;
    using ::strcat; using ::strncat; using ::strxfrm;
    using ::strlen; using ::strcmp; using ::strncmp; using ::strcoll;
    using ::strchr; using ::strrchr;
    using ::strspn; using ::strcspn; using ::strpbrk; using ::strstr; using ::strtok;
    using ::memchr; using ::memcmp; using ::memset; using ::strerror;

    // <cctype>
    using ::isalnum; using ::isalpha; using ::islower; using ::isupper;
    using ::isdigit; using ::isxdigit; using ::iscntrl; using ::isgraph;
    using ::isspace; using ::isblank; using ::isprint; using ::ispunct;
    using ::tolower; using ::toupper;

    // <cmath>
    using ::abs; using ::fabs; using ::fmod; using ::remainder; using ::remquo;
    using ::fma; using ::fmax; using ::fmin; using ::fdim; using ::nan; using ::nanf; using ::nanl;
    using ::exp; using ::exp2; using ::expm1;
    using ::log; using ::log10; using ::log2; using ::log1p;
    using ::pow; using ::sqrt; using ::cbrt; using ::hypot;
    using ::sin; using ::cos; using ::tan; using ::asin; using ::acos; using ::atan; using ::atan2;
    using ::sinh; using ::cosh; using ::tanh; using ::asinh; using ::acosh; using ::atanh;
    using ::erf; using ::erfc; using ::lgamma; using ::tgamma;
    using ::ceil; using ::floor; using ::trunc; using ::round;
    using ::lround; using ::llround; using ::nearbyint; using ::rint; using ::lrint; using ::llrint;
    using ::frexp; using ::ldexp; using ::modf; using ::scalbn; using ::scalbln;
    using ::ilogb; using ::logb; using ::nextafter; using ::nexttoward; using ::copysign;
    using ::fpclassify; using ::isfinite; using ::isinf; using ::isnan; using ::isnormal;
    using ::signbit; using ::isgreater; using ::isgreaterequal;
    using ::isless; using ::islessequal; using ::islessgreater; using ::isunordered;

    // <ctime>
    using ::time_t; using ::clock_t; using ::tm; using ::timespec;
    using ::clock; using ::time; using ::difftime; using ::mktime; using ::timespec_get;
    using ::asctime; using ::ctime; using ::gmtime; using ::localtime; using ::strftime;

    // <cwchar>
    using ::wchar_t; using ::wint_t; using ::mbstate_t;
    using ::fwprintf; using ::fwscanf; using ::swprintf; using ::swscanf;
    using ::vfwprintf; using ::vfwscanf; using ::vswprintf; using ::vswscanf;
    using ::vwprintf; using ::vwscanf; using ::wprintf; using ::wscanf;
    using ::fgetwc; using ::fgetws; using ::fputwc; using ::fputws;
    using ::getwc; using ::getwchar; using ::putwc; using ::putwchar; using ::ungetwc; using ::fwide;
    using ::wcstod; using ::wcstof; using ::wcstold;
    using ::wcstol; using ::wcstoll; using ::wcstoul; using ::wcstoull;
    using ::wcscpy; using ::wcsncpy; using ::wcscat; using ::wcsncat; using ::wcsxfrm;
    using ::wcslen; using ::wcscmp; using ::wcsncmp; using ::wcscoll;
    using ::wcschr; using ::wcsrchr; using ::wcsspn; using ::wcscspn;
    using ::wcspbrk; using ::wcsstr; using ::wcstok;
    using ::wmemchr; using ::wmemcmp; using ::wmemset; using ::wmemcpy; using ::wmemmove;
    using ::wcsftime; using ::mbrlen; using ::mbrtowc; using ::wcrtomb;
    using ::mbsinit; using ::mbsrtowcs; using ::wcsrtombs; using ::btowc; using ::wctob;

    // <cwctype>
    using ::wctype_t; using ::wctrans_t;
    using ::iswalnum; using ::iswalpha; using ::iswlower; using ::iswupper;
    using ::iswdigit; using ::iswxdigit; using ::iswcntrl; using ::iswgraph;
    using ::iswspace; using ::iswblank; using ::iswprint; using ::iswpunct;
    using ::iswctype; using ::wctype; using ::towlower; using ::towupper;
    using ::towctrans; using ::wctrans;

    // <cstdarg>
    using ::va_list;

    // <csetjmp>
    using ::jmp_buf; using ::longjmp;

    // <csignal>
    using ::sig_atomic_t; using ::signal; using ::raise;

    // <cuchar>
    using ::mbrtoc8; using ::c8rtomb;
    using ::mbrtoc16; using ::c16rtomb;
    using ::mbrtoc32; using ::c32rtomb;

    // <cinttypes>
    using ::imaxabs; using ::imaxdiv; using ::imaxdiv_t;
    using ::strtoimax; using ::strtoumax; using ::wcstoimax; using ::wcstoumax;

    // <clocale>
    using ::lconv; using ::setlocale; using ::localeconv;

    // <cfenv>
    using ::fenv_t; using ::fexcept_t;
    using ::feclearexcept; using ::fegetexceptflag; using ::feraiseexcept; using ::fesetexceptflag;
    using ::fetestexcept; using ::fegetround; using ::fesetround;
    using ::fegetenv; using ::feholdexcept; using ::fesetenv; using ::feupdateenv;
}
