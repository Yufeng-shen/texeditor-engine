#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
# Copyright (C) 2026 Yufeng Shen
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${ROOT_DIR}/build/pdftex-wasm"
if [ -z "${OUT_DIR:-}" ]; then
    if [ -d "${ROOT_DIR}/editor" ]; then
        OUT_DIR="${ROOT_DIR}/editor/vendor/wasm"
    else
        OUT_DIR="${ROOT_DIR}/build/wasm-out"
    fi
fi
EMSDK_DIR="${ROOT_DIR}/build/emsdk"
JOBS="$(sysctl -n hw.ncpu 2>/dev/null || nproc 2>/dev/null || echo 4)"

if [ -f "${EMSDK_DIR}/emsdk_env.sh" ]; then
    # shellcheck disable=SC1091
    EMSDK_QUIET=1 source "${EMSDK_DIR}/emsdk_env.sh" >/dev/null 2>&1 || true
fi

if ! command -v emcc >/dev/null 2>&1; then
    echo "Error: emcc not found. Run ./scripts/setup_emsdk.sh first." >&2
    exit 1
fi

EMCC="$(command -v emcc)"
export PATH="/usr/bin:/bin:/usr/sbin:/sbin:$(dirname "${EMCC}"):${PATH}"

if [ ! -f "${BUILD_DIR}/texk/web2c/Makefile" ]; then
    echo "Error: WASM build directory not configured. Run ./scripts/rebuild_pdftex_wasm.sh first." >&2
    exit 1
fi

echo "Building bibtex.o in ${BUILD_DIR}/texk/web2c..."
make -C "${BUILD_DIR}/texk/web2c" -j"${JOBS}" bibtex.o

mkdir -p "${OUT_DIR}"
cd "${BUILD_DIR}/texk/web2c"

echo "Linking ${OUT_DIR}/bibtex.js + bibtex.wasm..."
"${EMCC}" \
    -O2 -msimd128 -fwasm-exceptions -s SUPPORT_LONGJMP=wasm \
    -s MODULARIZE=1 \
    -s EXPORT_NAME=createBibTeXModule \
    -s ENVIRONMENT=web,worker,node \
    -s ALLOW_MEMORY_GROWTH=1 \
    -s INITIAL_MEMORY=33554432 \
    -s MAXIMUM_MEMORY=268435456 \
    -s STACK_SIZE=4194304 \
    -s EXIT_RUNTIME=0 \
    -s INVOKE_RUN=0 \
    -s FORCE_FILESYSTEM=1 \
    -s 'EXPORTED_RUNTIME_METHODS=["FS","ENV","callMain"]' \
    -s 'EXPORTED_FUNCTIONS=["_main"]' \
    bibtex.o \
    lib/lib.a \
    "${BUILD_DIR}/texk/kpathsea/.libs/libkpathsea.a" \
    -o "${OUT_DIR}/bibtex.js"

echo "Built BibTeX WASM artifacts:"
ls -lh "${OUT_DIR}/bibtex.js" "${OUT_DIR}/bibtex.wasm"
