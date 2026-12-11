#!/usr/bin/env bash
# Build cpplet itself to WebAssembly with Emscripten.
#
#   web/build.sh          # the playground: build-web/dist/, a static site
#   web/build.sh node     # build-web/cpplet-wasm, a drop-in ./cpplet under Node
#
# build-web/dist/ needs no server code and no special headers, and every URL in
# it is relative: copy the folder under any path of any static host. To embed
# the widget in a page of your own, see the top of web/playground.js.
#
# Needs em++ on PATH. Everything is written under build-web/.
set -euo pipefail

cd "$(dirname "$0")/.."
mode="${1:-browser}"
jobs="${JOBS:-$(sysctl -n hw.ncpu 2>/dev/null || nproc 2>/dev/null || echo 4)}"
out=build-web
mkdir -p "${out}/module"
# Keeps the Emscripten system-library cache out of the toolchain's own tree.
export EM_CACHE="${EM_CACHE:-${PWD}/${out}/emcache}"

common="-O2 -fwasm-exceptions -sALLOW_MEMORY_GROWTH=1 -sMAXIMUM_MEMORY=4GB"
common+=" -sINITIAL_MEMORY=256MB -sSTACK_SIZE=64MB -sEXIT_RUNTIME=1"

case "${mode}" in
    browser)
        target="${out}/module/cpplet.js"
        ldflags="${common} -sMODULARIZE=1 -sEXPORT_NAME=createCpplet"
        ldflags+=" -sENVIRONMENT=worker -sINVOKE_RUN=0"
        ldflags+=" -sEXPORTED_RUNTIME_METHODS=callMain,FS"
        ldflags+=" --preload-file std@/std"
        ;;
    node)
        target="${out}/cpplet-node.js"
        ldflags="${common} -sNODERAWFS=1"
        ;;
    *)  echo "usage: web/build.sh [browser|node]" >&2; exit 2 ;;
esac

make -j"${jobs}" CXX=em++ BUILD_DIR="${out}/obj" TARGET="${target}" \
    CXXFLAGS="-std=c++17 -O2 -fwasm-exceptions" LDFLAGS="${ldflags}" "${target}"

if [[ "${mode}" == node ]]; then
    printf '#!/bin/sh\nexec node "%s/%s" "$@"\n' "${PWD}" "${target}" \
        > "${out}/cpplet-wasm"
    chmod +x "${out}/cpplet-wasm"
fi

if [[ "${mode}" == browser ]]; then
    # make does not see the headers packed into cpplet.data.
    if [[ -n "$(find std -type f -newer "${out}/module/cpplet.data" -print -quit)" ]]; then
        rm "${target}"
        exec "$0" "${mode}"
    fi
    dist="${out}/dist"
    rm -rf "${dist}"
    mkdir -p "${dist}"
    cp web/index.html web/playground.js web/worker.js "${out}/module/cpplet.js" "${dist}/"
    cp -R web/examples "${dist}/examples"
    for f in cpplet.wasm cpplet.data; do
        gzip -9 -n -c "${out}/module/${f}" > "${dist}/${f}.gz"
    done
    printf '{"cpplet.wasm.gz": %d, "cpplet.data.gz": %d}\n' \
        "$(wc -c < "${dist}/cpplet.wasm.gz")" "$(wc -c < "${dist}/cpplet.data.gz")" \
        > "${dist}/sizes.json"
    du -sh "${dist}"
fi
