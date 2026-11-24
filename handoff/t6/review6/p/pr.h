#include <iostream>
inline void P1(long long v) { std::cout << ' ' << v; }
inline void P1(unsigned long long v) { std::cout << ' ' << std::hex << v << std::dec; }
inline void P1(double v) { std::cout << ' ' << v; }
inline void P1(const char* s) { std::cout << ' ' << s; }
inline void PE() { std::cout << '\n'; }
#define PI(x) P1((long long)(x))
#define PH(x) P1((unsigned long long)(x))
#define PD(x) P1((double)(x))
#define PS(x) P1(x)
