#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
# Copyright (C) 2026 Yufeng Shen
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
TL_SRC="${ROOT_DIR}/texlive-source"
TL_REF_FILE="${ROOT_DIR}/texlive-source.ref"   # Pinned upstream commit SHA (tracked in Git)
TL_URL="https://github.com/TeX-Live/texlive-source.git"
BUILD_DIR="${ROOT_DIR}/build/pdftex-debug"

# Use only Apple's toolchain. Otherwise tools from e.g. Anaconda (/opt/anaconda3/bin)
# or Homebrew can shadow /usr/bin/ar, ranlib, nm, pkg-config, ... and get baked into the build.
# rebuild_pdftex.sh uses the same PATH so configure and make always agree.
export PATH="/usr/bin:/bin:/usr/sbin:/sbin"

if [ ! -f "${TL_SRC}/configure" ]; then
    if [ -f "${TL_REF_FILE}" ]; then
        TL_REF="$(tr -d '[:space:]' < "${TL_REF_FILE}")"
        echo "Fetching pinned texlive-source commit ${TL_REF}..."
        git init -q "${TL_SRC}"
        git -C "${TL_SRC}" remote add origin "${TL_URL}"
        git -C "${TL_SRC}" fetch -q --depth 1 origin "${TL_REF}"
        git -C "${TL_SRC}" checkout -q FETCH_HEAD
    else
        echo "Cloning latest texlive-source (shallow) into ${TL_SRC}..."
        git clone --depth 1 "${TL_URL}" "${TL_SRC}"
        git -C "${TL_SRC}" rev-parse HEAD > "${TL_REF_FILE}"
        echo "Pinned upstream commit written to texlive-source.ref (commit this file)."
    fi
elif [ ! -f "${TL_REF_FILE}" ]; then
    # Existing clone from before pinning was added: record its commit
    git -C "${TL_SRC}" rev-parse HEAD > "${TL_REF_FILE}"
    echo "Recorded existing texlive-source commit in texlive-source.ref (commit this file)."
fi

# Seed and symlink tracked Web2C hook files from engine/tl-hooks/ into texlive-source/texk/web2c/
"${ROOT_DIR}/scripts/link_hooks.sh"

# Ensure local PDF.js runtime assets exist in editor/vendor/pdfjs/ when running inside the full editor repo
if [ -x "${ROOT_DIR}/scripts/fetch_pdfjs.sh" ]; then
    "${ROOT_DIR}/scripts/fetch_pdfjs.sh"
fi

mkdir -p "${BUILD_DIR}"
rm -f "${BUILD_DIR}/.toplevel-built"
cd "${BUILD_DIR}"

"${TL_SRC}/configure" \
    --disable-all-pkgs \
    --enable-pdftex \
    --disable-native-texlive-build \
    --disable-shared \
    --without-x \
    --disable-ipc \
    CPPFLAGS="-I${ROOT_DIR}/engine/include -I${ROOT_DIR}/engine/src" \
    CFLAGS="-g -O2" \
    CXXFLAGS="-g -O2"

echo "Configuration complete in ${BUILD_DIR}."
echo "Run ./scripts/rebuild_pdftex.sh to build pdftex."
