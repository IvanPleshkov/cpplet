#!/bin/bash
# placeholder-census.sh <tree-ir-dump> [-n N]
#
# Cluster the `(Placeholder "reason" @loc)` sites of a --dump-tree-ir dump
# (single-TU or whole-program) so a fix wave is ordered by impact, not by
# whichever site was read first. Prints:
#   1. total sites, functions total / with a Placeholder
#   2. histogram by reason (top N)
#   3. histogram by (reason, file) — one fix usually clears one cluster
#   4. for each of the top reasons, N example coordinates
# Reasons carry a specific tail after the colon once #979 lands (callee
# spelling, receiver type, statement kind); the histogram is on the FULL
# reason, so those tails are what makes clusters actionable.
set -u
dump=${1:?usage: $0 <tree-ir-dump> [-n N]}; N=${3:-12}
[ "${2:-}" = -n ] && N=$3
sites=$(grep -o '(Placeholder "[^"]*" @[^) ]*' "$dump" | sed -E 's/^\(Placeholder "//; s/" @/\t/')
total=$(printf '%s\n' "$sites" | grep -c .)
fnstat=$(awk '/\(Function /{fn++; hit=0} /\(Placeholder/{if(fn&&!hit){withph++;hit=1}} END{printf "functions=%d with_placeholders=%d", fn, withph}' "$dump")
echo "placeholders=$total $fnstat"
echo; echo "--- by reason (top $N)"
printf '%s\n' "$sites" | cut -f1 | sort | uniq -c | sort -rn | head -"$N"
echo; echo "--- by reason + file (top $N)"
printf '%s\n' "$sites" | awk -F'\t' '{loc=$2; sub(/:[0-9]+:[0-9]+$/, "", loc); if (loc ~ /^[0-9]+$/) loc="<this TU>"; print $1 "\t" loc}' \
    | sort | uniq -c | sort -rn | head -"$N"
echo; echo "--- examples (top 5 reasons × 3 sites)"
printf '%s\n' "$sites" | cut -f1 | sort | uniq -c | sort -rn | head -5 | sed -E 's/^ *[0-9]+ //' \
    | while IFS= read -r reason; do
        echo "[$reason]"
        printf '%s\n' "$sites" | awk -F'\t' -v r="$reason" '$1==r {print "    " $2}' | sort -u | head -3
      done
