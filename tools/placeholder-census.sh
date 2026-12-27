#!/bin/bash
# placeholder-census.sh <tree-ir-dump> [-n N]
#
# Cluster the `(Placeholder "reason" @loc)` sites of a --dump-tree-ir dump
# (single-TU or whole-program) so a fix wave is ordered by impact, not by
# whichever site was read first. Prints:
#   1. total sites SPLIT into concrete-key / dependent-key / [temp.inst]/3-dead,
#      functions total / with a Placeholder
#   2. histogram by reason (top N)              — CONCRETE-key bucket only
#   3. histogram by (reason, file) (top N)      — CONCRETE-key bucket only
#   4. for each of the top reasons, N example coordinates  — concrete only
#   5. the [temp.inst]/3-dead sites, by function — the unreachable list
#   6. the dependent-key instances, by site count — the noise list
# Reasons carry a specific tail after the colon once #979 lands (callee
# spelling, receiver type, statement kind); the histogram is on the FULL
# reason, so those tails are what makes clusters actionable.
#
# #1179 — the SPLIT is the point. `--dump-tree-ir` stamps ` dependent-key`
# on the header of every Function whose instance's registry KEY still
# contains a dependent argument (`Instance::key_is_dependent`, decided once
# at instantiate_materialize.cpp's `materialize_one`). Those bodies are decoys clang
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

# #1398 — the THIRD bucket, `dead`. cpplet instantiates EVERY member of a
# class-template instance eagerly, where [temp.inst]/3 instantiates a member
# function only when it is USED. So a move-only instance (`optional<M>`,
# `vector<unique_ptr<T>>`) gets a copy constructor / copy assignment body
# that the program never calls and that cannot be lowered — since #1337 the
# implicitly-DELETED copy is FOUND and the use is a loud Placeholder, where
# before it was a silent bitwise copy. Those sites are unreachable by
# construction, so counting them as debt makes the ladder measure code no
# program can run.
#
# The bucket must not swallow REAL debt, and the discriminator is whether
# the copy the Placeholder refuses is one the SOURCE demands or one cpplet
# mis-picked (a move ranked as a copy — #1264 — is a bug, not dead code).
# So a site is `dead` only when its enclosing Function is a member of a
# class-template INSTANCE (the name left of the last top-level `::`
# contains `<` and ends `>`), its reason is the deleted-COPY family
# (`no callable copy constructor` / `deleted copy assignment` — never the
# `move` spelling, where something DID try to move and could not), and it
# matches one of two shapes, each of which makes the enclosing member
# UNCALLABLE in any well-formed program:
#   (i)  the class the reason names is the type of one of the member's own
#        `const E&` parameters — `vector<T>::push_back(const T&)`,
#        `vector<T>::insert(pos, const T&)`, `pair<A,B>::pair(const A&,
#        const B&)`, `__umap_node<K,V>::__umap_node(const pair&)`,
#        `allocator_traits<A>::construct(…, const T&)`. Copying a
#        by-const-reference parameter is demanded by the signature; no
#        overload resolution can rescue it, so a call would be ill-formed.
#   (ii) the member IS the instance's COPY constructor or COPY assignment
#        operator (exactly two params, `this` plus `(Reference (Struct
#        <owner>))`) — `optional<M>::optional(const optional&)`. Copying
#        the members is demanded by [class.copy.ctor]/14.
# In both shapes clang, which compiles the same corpus, cannot have
# instantiated the body: it would have rejected it. Hence [temp.inst]/3.
#
# That argument holds only while cpplet's OWN verdict ("no callable copy
# constructor") is right, and the verdict IS the reason string — so a class
# that is genuinely copyable but whose copy cpplet MIS-PICKS would be waved
# through as dead, hiding real, reachable debt (`struct C2 { C2(C2&);
# C2(const C2&); };` — clang copies it, cpplet refuses). So the bucket
# demands a POSITIVE, independent fact: the class the reason NAMES must
# itself have a copy constructor / copy assignment operator the dump marks
# ` deleted` — the qualifier token `--dump-tree-ir` emits since #1398
# round 3 for `callable_select::is_deleted_function` (a user `= delete`, or
# #1337's implicit deletion; src/ir/dump.cpp). Reading the ABSENCE of a
# `(Body` instead — round 2 — was wrong: an `= default`ed copy member is
# emitted body-less too and a fully implicit one is not emitted at all, so
# `struct Outer { C2 m; int w; };` wrapping the mis-picked C2 was bucketed
# dead although the program CALLS the copy (round-2 review F5). A first
# pass indexes the deleted copy members; a class without one is CONCRETE.
# That is what makes this predicate STRICTER than no predicate at all in
# the only direction that matters.
# The twin implementation of this predicate is `dead_site()` in
# tools/ladder-judge.py — change BOTH.
#   dead       = unreachable by [temp.inst]/3. EXCLUDED from `concrete`, so
#                `placeholders` = concrete + dependent + dead.
#
# `--counts` prints ONLY the headline line and exits — the one place the
# `placeholders=/concrete=/dependent=` triple is computed, so
# tools/self-interp-ladder.sh and tools/self-interp-tu.sh report the same
# numbers as this census by construction instead of re-parsing the dump.
set -u
dump=${1:?usage: $0 <tree-ir-dump> [-n N | --counts]}; N=${3:-12}
# The awk below reads the dump TWICE (pass 1 indexes the classes whose copy
# member the dump marks ` deleted`), and the `functions=` line reads it a third time, so a
# pipe / process substitution / character device would silently produce an
# empty later pass. Refuse anything but a re-readable regular file.
case "$dump" in
    /dev/*|/proc/*) echo "$0: '$dump' is not re-readable; pass a real file" >&2; exit 2 ;;
esac
[ -f "$dump" ] || { echo "$0: '$dump' is not a regular file" >&2; exit 2; }
[ "${2:-}" = -n ] && N=$3
counts_only=0
[ "${2:-}" = --counts ] && counts_only=1

# One pass: attribute every Placeholder to the enclosing `(Function` HEADER
# (indent 2, name does not start with `(` — that filters the `(Function
# <ret> <params>)` spelling `dump_type` prints for a function-pointer TYPE)
# and emit `bucket \t reason \t loc \t function`.
sites=$(awk '
    # The owner of a qualified name: everything left of its last TOP-LEVEL
    # `::` (a `::` inside `<…>` belongs to a template argument).
    function owner_of(fn,   i, c, d, cut, owner, member) {
        d = 0; cut = 0
        for (i = 1; i <= length(fn); i++) {
            c = substr(fn, i, 1)
            if (c == "<") d++
            else if (c == ">") d--
            else if (c == ":" && d == 0 && substr(fn, i + 1, 1) == ":") {
                # A constructor can repeat its fully qualified class name.
                # Match the entire spelling, never strip namespaces globally.
                owner = substr(fn, 1, i - 1); member = substr(fn, i + 2)
                if (member == owner || member == "~" owner) return owner
                cut = i - 1
            }
        }
        return (cut > 0) ? substr(fn, 1, cut) : ""
    }
    # `(Param other (Reference (Struct X)))` -> `(Reference (Struct X))`.
    # Trimmed to the type own closing paren, NOT to the end of the line: a
    # BODY-LESS function — a deleted special member is exactly that — closes
    # on its last `(Param` line, so that line carries one extra `)`.
    function ptype_of(line,   t, i, c, d) {
        t = line; sub(/^ *\(Param /, "", t)
        sub(/^[A-Za-z_][A-Za-z0-9_]*/, "", t); sub(/^ +/, "", t)
        if (substr(t, 1, 1) != "(") return ""
        d = 0
        for (i = 1; i <= length(t); i++) {
            c = substr(t, i, 1)
            if (c == "(") d++
            else if (c == ")") { d--; if (d == 0) return substr(t, 1, i) }
        }
        return t
    }
    # The LEAF of a qualified class name: everything right of its last
    # TOP-LEVEL `::`. A constructor is named by the leaf, while the class is
    # named in full (`ir::StaticAssert::StaticAssert`), so the ctor index
    # must accept both spellings.
    function leaf_of(fn,   i, c, d, cut) {
        d = 0; cut = 0
        for (i = 1; i <= length(fn); i++) {
            c = substr(fn, i, 1)
            if (c == "<") d++
            else if (c == ">") d--
            else if (c == ":" && d == 0 && substr(fn, i + 1, 1) == ":") cut = i - 1
        }
        return (cut > 0) ? substr(fn, cut + 3) : fn
    }
    # The trailing qualifier words of a `(Function` header, "" when there are
    # none — the name itself carries spaces, so they are matched as a suffix.
    function quals_of(fn,   q) {
        q = ""
        if (match(fn, /( (constexpr|consteval|inline|virtual|deleted|dependent-key|no-body-called|no-body-extern|no-body))+$/))
            q = substr(fn, RSTART, RLENGTH)
        return q
    }
    # PASS 1 (#1398 round 3) closes the function it was reading and, if that
    # function was a class C copy constructor / copy assignment operator
    # carrying the ` deleted` token, records C as having NO usable copy /
    # copy assignment. That is the POSITIVE fact the bucket needs; round 2
    # read the ABSENCE of a `(Body`, which an `= default`ed or implicit copy
    # member shares with a deleted one (review F5).
    function p1_flush(   ) {
        if (p1fn == "") return
        if (p1nparam == 2 && p1owner != "" \
            && p1p2 == "(Reference (Struct " p1owner "))") {
            # The same copy-shaped member WITHOUT the token proves a usable
            # copy exists (round 3 review, F6: the dump spells `C&` and
            # `const C&` alike, so a deleted `C(C&)` beside a live
            # `C(const C&)` must not mark C).
            if (p1member == p1owner || p1member == p1head \
                || p1member == p1leaf || p1member == p1leafhead) {
                if (p1deleted) del_ctor[p1owner] = 1; else live_ctor[p1owner] = 1
            } else if (p1member == "operator=") {
                if (p1deleted) del_assign[p1owner] = 1; else live_assign[p1owner] = 1
            }
        }
        p1fn = ""
    }
    NR == FNR {
        if ($0 ~ /^  \(Function [^(]/) {
            p1_flush()
            fn = $0; sub(/^  \(Function /, "", fn)
            q = quals_of(fn); if (q != "") fn = substr(fn, 1, length(fn) - length(q))
            p1deleted = (index(q, " deleted") > 0)
            p1fn = fn; p1owner = owner_of(fn)
            p1member = substr(fn, length(p1owner) + 3)
            p1head = p1owner; sub(/<.*/, "", p1head)
            p1leaf = leaf_of(p1owner)
            p1leafhead = p1leaf; sub(/<.*/, "", p1leafhead)
            p1nparam = 0; p1p2 = ""
            next
        }
        if (p1fn != "" && $0 ~ /^    \(Param /) {
            p1nparam++
            if (p1nparam == 2) p1p2 = ptype_of($0)
            next
        }
        next
    }
    FNR == 1 { p1_flush() }          # the last function of pass 1
    /^  \(Function [^(]/ {
        fn = $0; sub(/^  \(Function /, "", fn);
        q = quals_of(fn); if (q != "") fn = substr(fn, 1, length(fn) - length(q));
        dep = (index(q, " dependent-key") > 0); infn = 1
        # #1398 — remember what the [temp.inst]/3-dead predicate needs; the
        # params arrive before the Body, so the verdict is complete by the
        # time any Placeholder is read.
        owner = owner_of(fn); member = substr(fn, length(owner) + 3)
        head = owner; sub(/<.*/, "", head)
        tmpl_inst = (owner != "" && index(owner, "<") > 0 \
                     && substr(owner, length(owner), 1) == ">")
        leaf = leaf_of(owner); leafhead = leaf; sub(/<.*/, "", leafhead)
        special = (tmpl_inst \
                   && (member == owner || member == head || member == leaf \
                       || member == leafhead || member == "operator="))
        nparam = 0; split("", ptype)
        next
    }
    infn && /^    \(Param / {
        nparam++
        ptype[nparam] = ptype_of($0)
        next
    }
    /\(Placeholder "/ {
        line = $0
        while (match(line, /\(Placeholder "[^"]*" @[^) ]*/)) {
            s = substr(line, RSTART, RLENGTH)
            sub(/^\(Placeholder "/, "", s); sub(/" @/, "\t", s)
            reason = s; sub(/\t.*/, "", reason)
            # #1398 — the two [temp.inst]/3-dead shapes; see the header.
            dead_site = 0
            if (infn && !dep && tmpl_inst \
                && reason ~ /: no callable copy constructor$|: deleted copy assignment$/) {
                cls = reason
                iscopyctor = (reason ~ /: no callable copy constructor$/)
                sub(/: no callable copy constructor$/, "", cls)
                sub(/: deleted copy assignment$/, "", cls)
                sub(/^.* of /, "", cls)
                # The POSITIVE FACT (round 3, F5): the dump must SAY this
                # copy member of that class is deleted. Without that token cpplet
                # mis-picked a copy that EXISTS, which is real, reachable
                # debt (`struct C2 { C2(C2&); C2(const C2&); };`).
                really_deleted = iscopyctor ? del_ctor[cls] : del_assign[cls]
                if (iscopyctor ? live_ctor[cls] : live_assign[cls]) really_deleted = 0   # F6 veto
                if (really_deleted) {
                    for (i = 2; i <= nparam; i++) {
                        if (ptype[i] == "(Reference (Struct " cls "))") dead_site = 1       # (i)
                        if (special && nparam == 2 \
                            && ptype[i] == "(Reference (Struct " owner "))") dead_site = 1  # (ii)
                    }
                }
            }
            if (infn && dep) b = "dep"
            else if (dead_site) b = "dead"
            else b = "con"
            printf "%s\t%s\t%s\n", b, s, fn
            line = substr(line, RSTART + RLENGTH)
        }
    }' "$dump" "$dump")
con=$(printf '%s\n' "$sites" | grep -c '^con' || true)
dep=$(printf '%s\n' "$sites" | grep -c '^dep' || true)
dead=$(printf '%s\n' "$sites" | grep -c '^dead' || true)
total=$((con + dep + dead))
fnstat=$(awk '/\(Function /{fn++; hit=0} /\(Placeholder/{if(fn&&!hit){withph++;hit=1}} END{printf "functions=%d with_placeholders=%d", fn, withph}' "$dump")
# #1938 — the silently DROPPED body, which is no Placeholder at all: a
# Function `--dump-tree-ir` marks ` no-body-called` (no body, nothing
# explains why — not deleted / defaulted / pure / an intrinsic — and some
# IR node of the module names it as its callee, by pointer, src/ir/dump.cpp
# `unexpectedly_bodyless`) traps "function 'X' has no body" when reached.
# `nobody` is the debt. `nobody_extern` (` no-body-extern`) is a CALLED
# body-less function of a single TU with no `main`, whose definition may
# legitimately live in a sibling TU (every `tools/self-interp-tu.sh` dump
# calls dozens) — it is debt only when a pre-existing function GAINS it,
# which is what the judge compares. `nobody_uncalled` (` no-body`:
# redeclarations, `--program` declarations whose definition merged into
# another Function, functions nothing calls) is context only.
# tools/ladder-judge.py view 1n reads the same tokens. A body-less Function
# with no params and no return type closes on its header line, hence the
# optional `)`. The classification itself lives in ONE place, the dump.
nobody=$(grep -cE '^  \(Function .* no-body-called\)?$' "$dump" || true)
nobody_extern=$(grep -cE '^  \(Function .* no-body-extern\)?$' "$dump" || true)
nobody_uncalled=$(grep -cE '^  \(Function .* no-body\)?$' "$dump" || true)
echo "placeholders=$total concrete=$con dependent=$dep dead=$dead nobody=$nobody nobody_extern=$nobody_extern nobody_uncalled=$nobody_uncalled $fnstat"
[ "$counts_only" = 1 ] && exit 0
if [ "$nobody" != 0 ]; then
    echo; echo "--- CALLED functions with no body (#1938; top $N) — each traps 'has no body' when reached"
    grep -E '^  \(Function .* no-body-called\)?$' "$dump" \
        | sed -E 's/^  \(Function //; s/ no-body-called\)?$//' | sort | uniq -c | sort -rn | head -"$N"
fi
conly=$(printf '%s\n' "$sites" | grep '^con' | cut -f2-)
# `printf` on an empty list still emits one empty line — since #1398 a dump
# CAN have zero concrete sites (all of them dead), so say so instead of
# printing a blank histogram row.
if [ "$con" = 0 ]; then
    echo; echo "--- by reason / by file / examples [concrete-key only]: none"
else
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
fi
# The unreachable list (#1398): the copy / move members of class-template
# instances that no program calls — one row per (function, reason).
echo; echo "--- [temp.inst]/3-dead sites (top $N: sites, function, reason) [EXCLUDED from concrete]"
printf '%s\n' "$sites" | grep '^dead' | awk -F'\t' '{print $4 "\t" $2}' \
    | sort | uniq -c | sort -rn | head -"$N"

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
