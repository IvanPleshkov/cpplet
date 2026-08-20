#!/usr/bin/env bash
# Generate the build-system benchmark corpus: K translation units sharing
# M synthetic headers of template-instantiation-heavy code. Self-contained
# on purpose — NO std/ includes — so the benchmark isolates compiler cost
# (lex + parse + instantiate) instead of measuring the std/ headers.
#
# Two variants of the same corpus are generated side by side:
#
#   tu_NNN.cpp   — every TU is a standalone program (its own main), for
#                  the per-process mode (a) and the T2 multi-input mode
#                  (b), which run each input as an independent
#                  compilation.
#   ptu_NNN.cpp  — the SAME per-TU computation as int tu_entry_NNN()
#   + driver.cpp   with no main; driver.cpp's main calls every entry and
#                  sums the failures. Together they are ONE program for
#                  the --program mode (c).
#
# Each TU checks a checksum over the templates it instantiated (entry
# functions return 0 only on a match), so a miscompile shows up as a
# nonzero exit in run.sh's table rather than as a silently wrong timing.
#
# Deterministic: same (K, M) → byte-identical corpus.
#
# usage: bench/gen.sh [-k num_tus] [-m num_headers] [-o outdir]
set -euo pipefail

K=20
M=5
OUTDIR="$(cd "$(dirname "$0")" && pwd)/generated"

while getopts "k:m:o:" opt; do
    case "$opt" in
        k) K="$OPTARG" ;;
        m) M="$OPTARG" ;;
        o) OUTDIR="$OPTARG" ;;
        *) echo "usage: $0 [-k num_tus] [-m num_headers] [-o outdir]" >&2; exit 2 ;;
    esac
done

mkdir -p "$OUTDIR"
rm -f "$OUTDIR"/h*.h "$OUTDIR"/tu_*.cpp "$OUTDIR"/ptu_*.cpp "$OUTDIR"/driver.cpp

fib() { # fib N — mirrors the Fib_<j> template so gen can bake the checksum
    local n=$1 a=0 b=1 t
    while [ "$n" -gt 0 ]; do t=$((a + b)); a=$b; b=$t; n=$((n - 1)); done
    echo "$a"
}

# --- M shared headers: five template families per header, names suffixed
# --- _<j> so the headers coexist in one TU without ODR clashes.
j=0
while [ "$j" -lt "$M" ]; do
    cat > "$OUTDIR/h$j.h" <<EOF
#pragma once
template <int N> struct Fib_$j {
    static const int value = Fib_$j<N - 1>::value + Fib_$j<N - 2>::value;
};
template <> struct Fib_$j<0> { static const int value = 0; };
template <> struct Fib_$j<1> { static const int value = 1; };
template <typename T> struct Box_$j { T v; T get() { return v; } };
template <typename T, int N> struct Chain_$j {
    Chain_$j<T, N - 1> inner;
    T pay;
    int depth() { return N + inner.depth(); }
};
template <typename T> struct Chain_$j<T, 0> { T pay; int depth() { return 0; } };
template <typename A, typename B> struct Pair_$j { A a; B b; };
template <typename T> T twice_$j(T x) { return x + x; }
EOF
    j=$((j + 1))
done

emit_includes() {
    local j=0
    while [ "$j" -lt "$M" ]; do
        echo "#include \"h$j.h\""
        j=$((j + 1))
    done
}

# Emit the body of TU i (between the braces): instantiate each family
# with (i, j)-varied parameters, so instance sets overlap across TUs
# (the sharing opportunity later stages must exploit) without being
# equal. Returns 0 only when acc matches the checksum gen bakes in.
emit_body() {
    local i=$1 j=0 f d1 d2 v a w expected=0
    echo "    int acc = 0;"
    while [ "$j" -lt "$M" ]; do
        f=$((10 + (i + j) % 8))
        d1=$((4 + (i + 2 * j) % 8))
        d2=$((3 + (i + 3 * j) % 7))
        v=$(((i * 7 + j * 3) % 101))
        a=$(((i * 5 + j) % 97))
        w=$(((i + j) % 50))
        echo "    acc = acc + Fib_$j<$f>::value;"
        echo "    Chain_$j<int, $d1> ci$j;"
        echo "    acc = acc + ci$j.depth();"
        echo "    Chain_$j<double, $d2> cd$j;"
        echo "    acc = acc + cd$j.depth();"
        echo "    Box_$j<int> b$j;"
        echo "    b$j.v = $v;"
        echo "    acc = acc + b$j.get();"
        echo "    Pair_$j<int, double> p$j;"
        echo "    p$j.a = $a;"
        echo "    acc = acc + p$j.a;"
        echo "    acc = acc + twice_$j($w);"
        expected=$((expected + $(fib "$f") + d1 * (d1 + 1) / 2 + d2 * (d2 + 1) / 2 + v + a + 2 * w))
        j=$((j + 1))
    done
    echo "    if (acc != $expected) { return 1; }"
    echo "    return 0;"
}

# --- K standalone TUs (modes a/b) + K main-less TUs (mode c).
i=0
while [ "$i" -lt "$K" ]; do
    n=$(printf '%03d' "$i")
    {
        emit_includes
        echo "int main() {"
        emit_body "$i"
        echo "}"
    } > "$OUTDIR/tu_$n.cpp"
    {
        emit_includes
        echo "int tu_entry_$n() {"
        emit_body "$i"
        echo "}"
    } > "$OUTDIR/ptu_$n.cpp"
    i=$((i + 1))
done

# --- the mode-(c) driver: one main over all K entries. Failures are
# --- non-negative, so the sum is zero exactly when every TU passed.
{
    i=0
    while [ "$i" -lt "$K" ]; do
        echo "int tu_entry_$(printf '%03d' "$i")();"
        i=$((i + 1))
    done
    echo "int main() {"
    echo "    int bad = 0;"
    i=0
    while [ "$i" -lt "$K" ]; do
        echo "    bad = bad + tu_entry_$(printf '%03d' "$i")();"
        i=$((i + 1))
    done
    echo "    if (bad != 0) { return 1; }"
    echo "    return 0;"
    echo "}"
} > "$OUTDIR/driver.cpp"

echo "bench corpus: $K TUs x $M shared headers (+ program variant) -> $OUTDIR"
