#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
# Copyright (C) 2026 Yufeng Shen
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${ROOT_DIR}/build/pdftex-debug"
STAMP="${BUILD_DIR}/.toplevel-built"
JOBS="$(sysctl -n hw.ncpu 2>/dev/null || nproc 2>/dev/null || echo 4)"

# Same clean toolchain PATH as configure_pdftex.sh (see comment there)
export PATH="/usr/bin:/bin:/usr/sbin:/sbin"

if [ ! -f "${BUILD_DIR}/Makefile" ]; then
    echo "Build directory not configured. Running configure_pdftex.sh first..."
    "${ROOT_DIR}/scripts/configure_pdftex.sh"
else
    "${ROOT_DIR}/scripts/link_hooks.sh"
fi

# First build: run the top-level make once so all dependencies
# (kpathsea, zlib, libpng, pplib, web2c tools) are built.
if [ ! -f "${STAMP}" ]; then
    echo "Running initial top-level build (dependencies + pdftex)..."
    make -C "${BUILD_DIR}" -j"${JOBS}"
    touch "${STAMP}"
fi

echo "Building pdftex in ${BUILD_DIR}/texk/web2c..."
# Touch utils.c if any file in engine/src or engine/include is newer than utils.o
UTILS_C="${ROOT_DIR}/engine/tl-hooks/pdftexdir/utils.c"
if [ -f "${UTILS_C}" ] && [ -n "$(find "${ROOT_DIR}/engine/src" "${ROOT_DIR}/engine/include" -type f -newer "${UTILS_C}" 2>/dev/null)" ]; then
    touch "${UTILS_C}"
fi
make -C "${BUILD_DIR}/texk/web2c" -j"${JOBS}" pdftex

echo "Built: ${BUILD_DIR}/texk/web2c/pdftex"
