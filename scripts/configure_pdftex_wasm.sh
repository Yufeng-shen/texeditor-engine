#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
# Copyright (C) 2026 Yufeng Shen
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
TL_SRC="${ROOT_DIR}/texlive-source"
BUILD_DIR="${ROOT_DIR}/build/pdftex-wasm"
EMSDK_DIR="${ROOT_DIR}/build/emsdk"

if [ -f "${EMSDK_DIR}/emsdk_env.sh" ]; then
    # shellcheck disable=SC1091
    EMSDK_QUIET=1 source "${EMSDK_DIR}/emsdk_env.sh" >/dev/null 2>&1 || true
fi

if ! command -v emcc >/dev/null 2>&1; then
    echo "Error: emcc not found. Run ./scripts/setup_emsdk.sh first." >&2
    exit 1
fi

EMCC="$(command -v emcc)"
EMXX="$(command -v em++)"
EMAR="$(command -v emar)"
EMRANLIB="$(command -v emranlib)"

# Ensure host web2c tools (tangle, ctangle, tie) exist from native build or TeX Live
NATIVE_WEB2C="${ROOT_DIR}/build/pdftex-debug/texk/web2c"
find_host_tool() {
    local name="$1"
    if [ -x "${NATIVE_WEB2C}/${name}" ]; then
        echo "${NATIVE_WEB2C}/${name}"
    elif [ -x "/Library/TeX/texbin/${name}" ]; then
        echo "/Library/TeX/texbin/${name}"
    elif command -v "${name}" >/dev/null 2>&1; then
        command -v "${name}"
    else
        echo ""
    fi
}

HOST_TANGLE="$(find_host_tool tangle)"
HOST_CTANGLE="$(find_host_tool ctangle)"
HOST_TIE="$(find_host_tool tie)"
HOST_OTANGLE="$(find_host_tool otangle)"
[ -z "${HOST_OTANGLE}" ] && HOST_OTANGLE="${HOST_TANGLE}"

if [ -z "${HOST_TANGLE}" ] || [ -z "${HOST_CTANGLE}" ] || [ -z "${HOST_TIE}" ]; then
    echo "Error: Host web2c tools (tangle, ctangle, tie) not found. Run ./scripts/rebuild_pdftex.sh first." >&2
    exit 1
fi

"${ROOT_DIR}/scripts/link_hooks.sh"

mkdir -p "${BUILD_DIR}"
rm -f "${BUILD_DIR}/.toplevel-built"
cd "${BUILD_DIR}"

BUILD_TRIPLET="$("${TL_SRC}/build-aux/config.guess")"
WASM_FLAGS="-O2 -msimd128 -fwasm-exceptions -s SUPPORT_LONGJMP=wasm"

export PATH="/usr/bin:/bin:/usr/sbin:/sbin:$(dirname "${EMCC}"):${PATH}"

# Cache Emscripten libc checks that Autoconf cross-compile might struggle with
export ac_cv_func_malloc_0_nonnull=yes
export ac_cv_func_realloc_0_nonnull=yes

"${TL_SRC}/configure" \
    --build="${BUILD_TRIPLET}" \
    --host=wasm32-unknown-emscripten \
    --disable-all-pkgs \
    --enable-pdftex \
    --disable-native-texlive-build \
    --disable-shared \
    --disable-largefile \
    --without-x \
    --disable-ipc \
    CC="${EMCC}" \
    CXX="${EMXX}" \
    AR="${EMAR}" \
    RANLIB="${EMRANLIB}" \
    BUILDCC="/usr/bin/clang" \
    BUILDCXX="/usr/bin/clang++" \
    BUILDAR="/usr/bin/ar" \
    BUILDRANLIB="/usr/bin/ranlib" \
    BUILDCFLAGS="-O2" \
    TANGLE="${HOST_TANGLE}" \
    TANGLEBOOT="${HOST_TANGLE}" \
    CTANGLE="${HOST_CTANGLE}" \
    CTANGLEBOOT="${HOST_CTANGLE}" \
    TIE="${HOST_TIE}" \
    OTANGLE="${HOST_OTANGLE}" \
    CPPFLAGS="-I${ROOT_DIR}/engine/include -I${ROOT_DIR}/engine/src -DZ_HAVE_UNISTD_H=1" \
    CFLAGS="${WASM_FLAGS}" \
    CXXFLAGS="${WASM_FLAGS}" \
    LDFLAGS="-fwasm-exceptions -s SUPPORT_LONGJMP=wasm"

echo "WASM configuration complete in ${BUILD_DIR}."
