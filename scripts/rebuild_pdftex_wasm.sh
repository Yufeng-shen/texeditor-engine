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
STAMP="${BUILD_DIR}/.toplevel-built"
JOBS="$(sysctl -n hw.ncpu 2>/dev/null || nproc 2>/dev/null || echo 4)"

if [ -f "${EMSDK_DIR}/emsdk_env.sh" ]; then
    # shellcheck disable=SC1091
    EMSDK_QUIET=1 source "${EMSDK_DIR}/emsdk_env.sh" >/dev/null 2>&1 || true
fi

if ! command -v emcc >/dev/null 2>&1; then
    echo "Error: emcc not found. Run ./scripts/setup_emsdk.sh first." >&2
    exit 1
fi

EMXX="$(command -v em++)"
EMAR="$(command -v emar)"
EMRANLIB="$(command -v emranlib)"
export PATH="/usr/bin:/bin:/usr/sbin:/sbin:$(dirname "${EMXX}"):${PATH}"

if [ ! -f "${BUILD_DIR}/Makefile" ]; then
    echo "WASM build directory not configured. Running configure_pdftex_wasm.sh first..."
    "${ROOT_DIR}/scripts/configure_pdftex_wasm.sh"
else
    "${ROOT_DIR}/scripts/link_hooks.sh"
fi

if [ ! -f "${STAMP}" ]; then
    echo "Running initial top-level WASM sub-configures and library builds..."
    make -C "${BUILD_DIR}" CONF_SUBDIRS="texk/kpathsea" MAKE_SUBDIRS="" recurse
    make -C "${BUILD_DIR}/libs" CONF_SUBDIRS="zlib libpng xpdf" MAKE_SUBDIRS="" recurse
    make -C "${BUILD_DIR}/texk" CONF_SUBDIRS="web2c" MAKE_SUBDIRS="" recurse
    make -C "${BUILD_DIR}/libs/zlib" -j"${JOBS}" ZLIB_DEFINES="-DZ_HAVE_UNISTD_H=1"
    make -C "${BUILD_DIR}/libs/libpng" -j"${JOBS}"
    rm -f "${BUILD_DIR}/libs/xpdf/libxpdf.a"
    make -C "${BUILD_DIR}/libs/xpdf" -j"${JOBS}" AR="${EMAR}" RANLIB="${EMRANLIB}"
    make -C "${BUILD_DIR}/texk/kpathsea" -j"${JOBS}" paths.h libkpathsea.la
    make -C "${BUILD_DIR}/texk/web2c/lib" -j"${JOBS}" AR="${EMAR}" RANLIB="${EMRANLIB}"
    make -C "${BUILD_DIR}/texk/web2c/web2c" -j"${JOBS}"
    touch "${STAMP}"
fi

UTILS_C="${ROOT_DIR}/engine/tl-hooks/pdftexdir/utils.c"
if [ -f "${UTILS_C}" ] && [ -n "$(find "${ROOT_DIR}/engine/src" "${ROOT_DIR}/engine/include" -type f -newer "${UTILS_C}" 2>/dev/null)" ]; then
    touch "${UTILS_C}"
fi

make -C "${BUILD_DIR}/libs/xpdf" -j"${JOBS}" AR="${EMAR}" RANLIB="${EMRANLIB}"
make -C "${BUILD_DIR}/texk/web2c/lib" -j"${JOBS}" AR="${EMAR}" RANLIB="${EMRANLIB}"
make -C "${BUILD_DIR}/texk/web2c/web2c" -j"${JOBS}"
make -C "${BUILD_DIR}/texk/web2c" -j"${JOBS}" \
    libmd5.a libpdftex.a pdftexdir/etex_version.h pdftexdir/pdftex_version.h
make -C "${BUILD_DIR}/texk/web2c" -j"${JOBS}" \
    pdftexdir/pdftex-pdftexextra.o synctexdir/pdftex-synctex.o \
    pdftex-pdftexini.o pdftex-pdftex0.o pdftex-pdftex-pool.o

mkdir -p "${OUT_DIR}"
cd "${BUILD_DIR}/texk/web2c"

echo "Linking ${OUT_DIR}/pdftex.js + pdftex.wasm..."
"${EMXX}" \
    -O2 -msimd128 -fwasm-exceptions -s SUPPORT_LONGJMP=wasm \
    -Wl,--wrap=kpathsea_find_file_generic \
    -s MODULARIZE=1 \
    -s EXPORT_NAME=createTeXEditorModule \
    -s ENVIRONMENT=web,worker,node \
    -s ALLOW_MEMORY_GROWTH=1 \
    -s INITIAL_MEMORY=134217728 \
    -s MAXIMUM_MEMORY=1073741824 \
    -s STACK_SIZE=8388608 \
    -s EXIT_RUNTIME=0 \
    -s INVOKE_RUN=0 \
    -s FORCE_FILESYSTEM=1 \
    -s 'EXPORTED_RUNTIME_METHODS=["FS","ENV","callMain","ccall","cwrap","UTF8ToString","stringToUTF8","lengthBytesUTF8","HEAPU8"]' \
    -s 'EXPORTED_FUNCTIONS=["_main","_texeditor_wasm_dispatch","_texeditor_wasm_get_base_pdf_ptr","_texeditor_wasm_get_base_pdf_len","_texeditor_wasm_get_delta_pdf_ptr","_texeditor_wasm_get_delta_pdf_len","_malloc","_free"]' \
    pdftexdir/pdftex-pdftexextra.o \
    synctexdir/pdftex-synctex.o \
    pdftex-pdftexini.o \
    pdftex-pdftex0.o \
    pdftex-pdftex-pool.o \
    libpdftex.a \
    "${BUILD_DIR}/libs/libpng/libpng.a" \
    "${BUILD_DIR}/libs/zlib/libz.a" \
    "${BUILD_DIR}/libs/xpdf/libxpdf.a" \
    libmd5.a \
    lib/lib.a \
    "${BUILD_DIR}/texk/kpathsea/.libs/libkpathsea.a" \
    -o "${OUT_DIR}/pdftex.js"

echo "Building bibtex.js + bibtex.wasm..."
"${ROOT_DIR}/scripts/build_bibtex_wasm.sh"

if [ -f "${ROOT_DIR}/scripts/build_wasm_assets.mjs" ]; then
    echo "Generating WASM pdflatex.fmt and core_texmf.pack..."
    node "${ROOT_DIR}/scripts/build_wasm_assets.mjs"
fi

echo "Built WASM artifacts in ${OUT_DIR}:"
ls -lh "${OUT_DIR}"
