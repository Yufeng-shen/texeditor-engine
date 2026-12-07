#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
# Copyright (C) 2026 Yufeng Shen
set -euo pipefail

# Cleans build outputs and (optionally) undoes the hook symlinks.
# Never touches engine/ (your tracked code and hook copies).
#
# Usage:
#   ./scripts/clean.sh            # Remove build/pdftex-debug (needed after changing configure options)
#   ./scripts/clean.sh --unlink   # Also restore upstream files in texlive-source/ from their .orig backups
#   ./scripts/clean.sh --all      # Also delete texlive-source/ entirely (re-cloned at the pinned commit)

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${ROOT_DIR}/build/pdftex-debug"
TL_SRC="${ROOT_DIR}/texlive-source"
WEB2C_DIR="${TL_SRC}/texk/web2c"

MODE="${1:-build}"
case "${MODE}" in
    build|--unlink|--all) ;;
    *) echo "Usage: $0 [--unlink | --all]"; exit 1 ;;
esac

if [ -d "${BUILD_DIR}" ]; then
    echo "Removing ${BUILD_DIR}..."
    rm -rf "${BUILD_DIR}"
fi

# Formats made by an old binary are incompatible with a new one
if ls "${ROOT_DIR}"/*.fmt >/dev/null 2>&1; then
    echo "Removing stale .fmt files in ${ROOT_DIR}..."
    rm -f "${ROOT_DIR}"/*.fmt
fi

if [ "${MODE}" = "--unlink" ] && [ -d "${WEB2C_DIR}" ]; then
    # Replace each symlink with the upstream original saved as <file>.orig
    while IFS= read -r -d '' orig; do
        target="${orig%.orig}"
        if [ -L "${target}" ] || [ ! -e "${target}" ]; then
            rm -f "${target}"
            mv "${orig}" "${target}"
            echo "Restored upstream: ${target#${TL_SRC}/}"
        fi
    done < <(find "${WEB2C_DIR}" -name '*.orig' -print0)
fi

if [ "${MODE}" = "--all" ] && [ -d "${TL_SRC}" ]; then
    echo "Removing ${TL_SRC}..."
    rm -rf "${TL_SRC}"
fi

echo "Clean complete. Next: ./scripts/configure_pdftex.sh && ./scripts/rebuild_pdftex.sh"
