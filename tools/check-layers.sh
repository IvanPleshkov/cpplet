#!/usr/bin/env bash
# The include boundaries of docs/design/codegen.md §2.1: which directories of
# src/ a layer may include. A layer that cannot name a C++ entity cannot
# start deciding its semantics.
#
# Usage: tools/check-layers.sh        (CI; prints every violation, exit 1)
set -u
cd "$(git -C "$(dirname "$0")" rev-parse --show-toplevel)"

violations=0
# $1 = files' directory, the rest = include prefixes the layer may use.
layer() {
    local dir="$1" line path ok allowed
    shift
    while IFS= read -r line; do
        path="$(sed 's/.*#include "\([^"]*\)".*/\1/' <<< "${line}")"
        ok=0
        for allowed in "$@"; do [[ "${path}" == "${allowed}"* ]] && ok=1; done
        if [[ ${ok} -eq 0 ]]; then
            echo "${line%%:#*}: ${dir} may not include ${path}"
            violations=$((violations + 1))
        fi
    done < <(grep -rn '^#include "' "${dir}" | sed 's/: *#/:#/')
}

layer src/lir                 lir/ ir/ target/
layer src/backends/c          backends/c/ backends/code_generator.h lir/ target/ text_format.h
layer src/backends/cps_interp backends/cps_interp/ backends/interp_ops.h backends/address_space.h \
                              backends/program_runner.h ir/ runtime/ target/ util/
layer src/rt                  rt/ runtime/ ir/soft ir/wide.h ir/nan_result.h text_format.h target/

if [[ ${violations} -ne 0 ]]; then
    echo "layers: ${violations} include(s) cross a boundary (docs/design/codegen.md §2.1)"
    exit 1
fi
echo "layers: ok"
