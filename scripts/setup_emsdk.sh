#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
# Copyright (C) 2026 Yufeng Shen
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
EMSDK_DIR="${ROOT_DIR}/build/emsdk"

if command -v emcc >/dev/null 2>&1; then
    echo "Found emcc on PATH: $(command -v emcc)"
    emcc --version | head -n 1
    exit 0
fi

if [ ! -f "${EMSDK_DIR}/emsdk" ]; then
    echo "Cloning emsdk into ${EMSDK_DIR}..."
    mkdir -p "${ROOT_DIR}/build"
    git clone --depth 1 https://github.com/emscripten-core/emsdk.git "${EMSDK_DIR}"
fi

echo "Installing and activating latest Emscripten SDK in ${EMSDK_DIR}..."
"${EMSDK_DIR}/emsdk" install latest
"${EMSDK_DIR}/emsdk" activate latest

echo "Emscripten SDK ready at ${EMSDK_DIR}."
