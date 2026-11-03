#!/bin/bash
# #2328: a rung's exact TU list must also link and execute on the host.
# Run after make; this catches missing dependencies even when cpplet's
# interpreted probe never reaches the unresolved function.
set -u
cd "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)" || exit 1
out=$(mktemp -d "${TMPDIR:-/tmp}/cpplet-rung-host.XXXXXX") || exit 1
trap 'rm -rf "$out"' EXIT
failed=0
for rung in p1 p2 p3 p4 p5 p6 p7 parser tparser scopes resolve instantiate lower execute driver; do
    HOST=only tools/self-interp-rung.sh "$rung" "$out/$rung" > "$out/$rung.log" 2>&1
    rc=$?
    if [ "$rc" -eq 42 ]; then
        echo "PASS host rung $rung"
    else
        echo "FAIL host rung $rung (exit $rc; expected 42)"
        cat "$out/$rung.log"
        failed=1
    fi
done
exit "$failed"
