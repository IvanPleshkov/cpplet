#!/bin/bash
# placeholder-census.sh <tree-ir-dump> [-n N]
#
# Cluster the `(Placeholder "reason" @loc)` sites of a --dump-tree-ir dump
# (single-TU or whole-program) so a fix wave is ordered by impact, not by
# whichever site was read first. Prints:
#   1. total sites SPLIT into concrete-key / dependent-key, functions total /
#      with a Placeholder
#   2. histogram by reason (top N)              — CONCRETE-key bucket only
#   3. histogram by (reason, file) (top N)      — CONCRETE-key bucket only
#   4. for each of the top reasons, N example coordinates  — concrete only
#   5. the dependent-key instances, by site count — the noise list
# Reasons carry a specific tail after the colon once #979 lands (callee
# spelling, receiver type, statement kind); the histogram is on the FULL
# reason, so those tails are what makes clusters actionable.
#
# #1179 — the SPLIT is the point. `--dump-tree-ir` stamps ` dependent-key`
# on the header of every Function whose instance's registry KEY still
# contains a dependent argument (`Instance::key_is_dependent`, decided once
# at instantiate.cpp's `materialize_one`). Those bodies are decoys clang
# never instantiates — `reverse_iterator<iterator>`, `begin<C>`,
# `__begin_fn::operator()<R&>` (#991 #1066 #1067 #992) — and they carry the
# bulk of the sites. Reading the total alone hides a REAL regression inside
# the order-of-magnitude drop a decoy-removing step produces, and makes a
# step that adds one decoy look like a regression. So:
#   concrete   = the debt. Must not get worse.
#   dependent  = the noise. May only fall; the C steps remove it at the
#                source (per-instance alias decls).
# A template PRIMARY carries no key and is NOT stamped, so its sites are in
# `concrete` — a constant offset, not debt that any C step can move.
#
# `--counts` prints ONLY the headline line and exits — the one place the
# `placeholders=/concrete=/dependent=` triple is computed, so
# tools/self-interp-ladder.sh and tools/self-interp-tu.sh report the same
# numbers as this census by construction instead of re-parsing the dump.
set -u
dump=${1:?usage: $0 <tree-ir-dump> [-n N | --counts]}; N=${3:-12}
[ "${2:-}" = -n ] && N=$3
counts_only=0
[ "${2:-}" = --counts ] && counts_only=1

# One pass: attribute every Placeholder to the enclosing `(Function` HEADER
# (indent 2, name does not start with `(` — that filters the `(Function
# <ret> <params>)` spelling `dump_type` prints for a function-pointer TYPE)
# and emit `bucket \t reason \t loc \t function`.
sites=$(awk '
    /^  \(Function [^(]/ {
        fn = $0; sub(/^  \(Function /, "", fn);
        sub(/ (constexpr|consteval|inline|virtual|dependent-key)+$/, "", fn);
        dep = (index($0, " dependent-key") > 0); infn = 1; next
    }
    /\(Placeholder "/ {
        line = $0
        while (match(line, /\(Placeholder "[^"]*" @[^) ]*/)) {
            s = substr(line, RSTART, RLENGTH)
            sub(/^\(Placeholder "/, "", s); sub(/" @/, "\t", s)
            printf "%s\t%s\t%s\n", (infn && dep) ? "dep" : "con", s, fn
            line = substr(line, RSTART + RLENGTH)
        }
    }' "$dump")
con=$(printf '%s\n' "$sites" | grep -c '^con' || true)
dep=$(printf '%s\n' "$sites" | grep -c '^dep' || true)
total=$((con + dep))
fnstat=$(awk '/\(Function /{fn++; hit=0} /\(Placeholder/{if(fn&&!hit){withph++;hit=1}} END{printf "functions=%d with_placeholders=%d", fn, withph}' "$dump")
echo "placeholders=$total concrete=$con dependent=$dep $fnstat"
[ "$counts_only" = 1 ] && exit 0
conly=$(printf '%s\n' "$sites" | grep '^con' | cut -f2-)
echo; echo "--- by reason (top $N) [concrete-key only]"
printf '%s\n' "$conly" | cut -f1 | sort | uniq -c | sort -rn | head -"$N"
echo; echo "--- by reason + file (top $N) [concrete-key only]"
printf '%s\n' "$conly" | awk -F'\t' '{loc=$2; sub(/:[0-9]+:[0-9]+$/, "", loc); if (loc ~ /^[0-9]+$/) loc="<this TU>"; print $1 "\t" loc}' \
    | sort | uniq -c | sort -rn | head -"$N"
echo; echo "--- examples (top 5 reasons × 3 sites) [concrete-key only]"
printf '%s\n' "$conly" | cut -f1 | sort | uniq -c | sort -rn | head -5 | sed -E 's/^ *[0-9]+ //' \
    | while IFS= read -r reason; do
        echo "[$reason]"
        printf '%s\n' "$conly" | awk -F'\t' -v r="$reason" '$1==r {print "    " $2}' | sort -u | head -3
      done
# The noise list: which decoy KEYS carry the dependent sites, and where.
# The key is the function name cut at its last TOP-LEVEL `::` (a `::` inside
# `<…>` belongs to a template argument, not to the owner).
echo; echo "--- dependent-key instances (top $N: sites, key, file)"
printf '%s\n' "$sites" | grep '^dep' | awk -F'\t' '{
    fn = $4; d = 0; cut = 0
    for (i = 1; i <= length(fn); i++) {
        c = substr(fn, i, 1)
        if (c == "<") d++
        else if (c == ">") d--
        else if (c == ":" && d == 0 && substr(fn, i + 1, 1) == ":") cut = i - 1
    }
    key = (cut > 0) ? substr(fn, 1, cut) : fn
    loc = $3; sub(/:[0-9]+:[0-9]+$/, "", loc); if (loc ~ /^[0-9]+$/) loc = "<this TU>"
    print key "\t" loc
}' | sort | uniq -c | sort -rn | head -"$N"
