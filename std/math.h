#pragma once

// C-compatibility header ([support.c.headers]): the names of <cmath> in the global namespace, and no other name of
// `std`. `lerp` and the special functions stay there ([support.c.headers.other]/1).

#include "cmath"
using std::abs; using std::acos; using std::asin; using std::atan;
using std::atan2; using std::cos; using std::sin; using std::tan; using std::acosh; using std::asinh;
using std::atanh; using std::cosh; using std::sinh; using std::tanh; using std::exp; using std::exp2;
using std::expm1; using std::frexp; using std::ilogb; using std::ldexp; using std::log; using std::log10;
using std::log1p; using std::log2; using std::logb; using std::modf; using std::scalbn; using std::scalbln;
using std::cbrt; using std::fabs; using std::hypot; using std::pow; using std::sqrt; using std::erf;
using std::erfc; using std::lgamma; using std::tgamma; using std::ceil; using std::floor;
using std::nearbyint; using std::rint; using std::lrint; using std::llrint; using std::lround;
using std::llround; using std::round; using std::trunc; using std::fmod; using std::remainder;
using std::remquo; using std::copysign; using std::nan; using std::nextafter; using std::nexttoward;
using std::nextup; using std::nextdown; using std::fdim; using std::fmax; using std::fmin; using std::fma;
using std::fpclassify; using std::isfinite; using std::isinf; using std::isnan; using std::isnormal;
using std::signbit; using std::isgreater; using std::isgreaterequal; using std::isless;
using std::islessequal; using std::islessgreater; using std::isunordered; using std::fmaximum;
using std::fmaximum_num; using std::fmaximum_mag; using std::fmaximum_mag_num; using std::fminimum;
using std::fminimum_num; using std::fminimum_mag; using std::fminimum_mag_num;
