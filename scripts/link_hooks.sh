#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
# Copyright (C) 2026 Yufeng Shen
set -euo pipefail

# Manages symlinks between tracked files in engine/tl-hooks/ and
# upstream texlive-source/texk/web2c/ so edits in either location
# are automatically tracked in the main TeXEditor Git repository.
#
# Usage:
#   ./scripts/link_hooks.sh                  # Seed default hook files (if needed) & link all files in engine/tl-hooks/
#   ./scripts/link_hooks.sh --track <path>   # Start tracking a new file relative to texlive-source/texk/web2c/

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
WEB2C_DIR="${ROOT_DIR}/texlive-source/texk/web2c"
HOOKS_DIR="${ROOT_DIR}/engine/tl-hooks"

if [ ! -d "${WEB2C_DIR}" ]; then
    echo "Error: ${WEB2C_DIR} not found. Run ./scripts/configure_pdftex.sh first."
    exit 1
fi

# Default Web2C files we hook for Incremental PdfTeX:
DEFAULT_HOOK_FILES=(
    "pdftexdir/pdftex.defines"
    "pdftexdir/pdftex.ch"
    "pdftexdir/ptexlib.h"
    "pdftexdir/utils.c"     # Hosts the #include of engine/src/texeditor_engine.c
)

# Line appended to pdftexdir/utils.c so our engine code is compiled into pdftex
ENGINE_INCLUDE_LINE='#include "texeditor_engine.c" /* TeXEditor incremental engine */'

track_and_link_file() {
    local rel_path="$1"
    local target_in_tl="${WEB2C_DIR}/${rel_path}"
    local tracked_in_repo="${HOOKS_DIR}/${rel_path}"

    mkdir -p "$(dirname "${tracked_in_repo}")"

    # 1. If the file is not yet in engine/tl-hooks/, seed it from texlive-source
    if [ ! -f "${tracked_in_repo}" ]; then
        if [ ! -f "${target_in_tl}" ]; then
            echo "Warning: ${target_in_tl} does not exist in texlive-source; skipping."
            return
        fi
        echo "Seeding ${rel_path} into engine/tl-hooks/${rel_path}..."
        cp "${target_in_tl}" "${tracked_in_repo}"
    fi

    # 2. Back up the upstream original once (.orig) before replacing with symlink
    if [ -f "${target_in_tl}" ] && [ ! -L "${target_in_tl}" ]; then
        if [ ! -f "${target_in_tl}.orig" ]; then
            cp "${target_in_tl}" "${target_in_tl}.orig"
        fi
        rm -f "${target_in_tl}"
    fi

    # 3. Create or update the symlink in texlive-source/texk/web2c/
    if [ ! -L "${target_in_tl}" ] || [ "$(readlink "${target_in_tl}")" != "${tracked_in_repo}" ]; then
        ln -sf "${tracked_in_repo}" "${target_in_tl}"
        echo "Linked: texlive-source/texk/web2c/${rel_path} -> engine/tl-hooks/${rel_path}"
    fi
}

if [ "${1:-}" = "--track" ]; then
    if [ -z "${2:-}" ]; then
        echo "Usage: $0 --track <path-relative-to-texk/web2c>"
        echo "Example: $0 --track pdftexdir/pdftex.web"
        exit 1
    fi
    track_and_link_file "$2"
    exit 0
fi

# Seed default hook files if not yet present in engine/tl-hooks/
for rel_path in "${DEFAULT_HOOK_FILES[@]}"; do
    track_and_link_file "${rel_path}"
done

# Link any other files already present under engine/tl-hooks/
while IFS= read -r -d '' file; do
    rel_path="${file#${HOOKS_DIR}/}"
    if [ "${rel_path}" != "README.md" ]; then
        track_and_link_file "${rel_path}"
    fi
done < <(find "${HOOKS_DIR}" -type f ! -name '.*' -print0)

# Ensure the tracked utils.c includes our engine code (added once)
UTILS_TRACKED="${HOOKS_DIR}/pdftexdir/utils.c"
if [ -f "${UTILS_TRACKED}" ] && ! grep -qF '#include "texeditor_engine.c"' "${UTILS_TRACKED}"; then
    printf '\n%s\n' "${ENGINE_INCLUDE_LINE}" >> "${UTILS_TRACKED}"
    echo "Appended engine include to engine/tl-hooks/pdftexdir/utils.c"
fi

