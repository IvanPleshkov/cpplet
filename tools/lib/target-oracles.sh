# Sourced by the target oracle scripts (#2300 T6 S1): the registry's
# triples and each one's oracle compilers, read from the driver and from
# tools/target-oracles.txt — so no script spells a triple. Needs $cpplet
# and $gxx set by the caller, and the repo root as the working directory.

# The table (TARGET_ORACLES_TABLE overrides it — the scripts' own tests
# point it at a table with a missing toolchain).
oracle_table=${TARGET_ORACLES_TABLE:-tools/target-oracles.txt}

# The canonical triple of every description the registry knows, default
# first, one per line (the driver's own list: `--dump-target` names the
# default; an unknown triple is answered with every canonical one).
registry_triples() {
    local default known t
    default=$("$cpplet" --dump-target | sed -n '1s|^// cpplet --dump-target: ||p')
    known=$("$cpplet" --target=cpplet-no-such-triple --dump-target 2>&1 \
            | sed -n 's/.*(use \(.*\))$/\1/p' | sed 's/ or / /g; s/,/ /g')
    [ -n "$default" ] && [ -n "$known" ] || return 1
    echo "$default"
    for t in $known; do [ "$t" = "$default" ] || echo "$t"; done
}

# oracle_line <triple> → the table line's fields 2 and 3, `argv|packages`;
# rc 1 (and nothing printed) for a triple with no line.
oracle_line() {
    grep -v '^#' "$oracle_table" | awk -F'|' -v t="$1" '
        $1 == t { print $2 "|" $3; found = 1; exit } END { exit !found }'
}

# set_gxx_argv <triple> → the array `gxx_argv` (GXX replaced by $gxx);
# rc 1 for a triple with no line.
set_gxx_argv() {
    local line w
    line=$(oracle_line "$1") || return 1
    gxx_argv=()
    for w in ${line%%|*}; do
        if [ "$w" = GXX ]; then gxx_argv+=("$gxx"); else gxx_argv+=("$w"); fi
    done
}

# table_triples → every canonical triple with a table line, one per line.
table_triples() {
    grep -v '^#' "$oracle_table" | cut -s -d'|' -f1
}

# set_run_argv <triple> → the array `run_argv`: the runner column's argv
# prefix (empty: run natively); rc 1 for a triple with no line.
set_run_argv() {
    local line w
    line=$(grep -v '^#' "$oracle_table" | awk -F'|' -v t="$1" '
        $1 == t { print $4; found = 1; exit } END { exit !found }') || return 1
    run_argv=()
    for w in $line; do run_argv+=("$w"); done
}

# hosted_packages <triple> → the packages column.
hosted_packages() {
    local line
    line=$(oracle_line "$1") || return 1
    echo "${line#*|}"
}
