// Second TU of float_literal_keys_distinct_two_tu.in: the same floating
// NTTP values, spelled differently, must reach the SAME instances (and
// so the same statics) the primary TU wrote.
template <double D> struct Dbl {
    static int n;
};
template <double D> int Dbl<D>::n = 0;

int read_one_point_five() { return Dbl<1.50>::n; }
int read_two_point_five() { return Dbl<25e-1>::n; }
int read_point_three() { return Dbl<0.3>::n; }
int read_point_three_ulp() { return Dbl<0.30000000000000004>::n; }
