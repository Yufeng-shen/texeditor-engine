# SPDX-License-Identifier: AGPL-3.0-or-later
# Copyright (C) 2026 Yufeng Shen
# Configure native Windows pdftex (MSYS2 / MinGW-w64 UCRT64 or MINGW64 shell)
$ErrorActionPreference = "Stop"

$RootDir = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$BuildDir = Join-Path $RootDir "build\pdftex-win32"

$BashExe = @("C:\msys64\usr\bin\bash.exe", "bash.exe") | Where-Object { Get-Command $_ -ErrorAction SilentlyContinue } | Select-Object -First 1
if (-not $BashExe) {
    throw "MSYS2 bash.exe not found. Install MSYS2 (ucrt64/mingw64 toolchain, make, autoconf, perl) to build pdftex.exe on Windows."
}

$RootUnix = (& $BashExe -lc "cygpath -u '$RootDir'").Trim()
$BuildUnix = (& $BashExe -lc "mkdir -p '$BuildDir' && cygpath -u '$BuildDir'").Trim()

& $BashExe -lc @"
set -euo pipefail
export PATH="/ucrt64/bin:/mingw64/bin:/usr/bin:/bin:\$PATH"
cd "$RootUnix"
TL_SRC="$RootUnix/texlive-source"
TL_REF_FILE="$RootUnix/texlive-source.ref"
TL_URL="https://github.com/TeX-Live/texlive-source.git"
if [ ! -f "\$TL_SRC/configure" ]; then
    if [ -f "\$TL_REF_FILE" ]; then
        TL_REF="\$(tr -d '[:space:]' < "\$TL_REF_FILE")"
        echo "Fetching pinned texlive-source commit \$TL_REF..."
        git init -q "\$TL_SRC"
        git -C "\$TL_SRC" remote add origin "\$TL_URL"
        git -C "\$TL_SRC" fetch -q --depth 1 origin "\$TL_REF"
        git -C "\$TL_SRC" checkout -q FETCH_HEAD
    else
        echo "Cloning latest texlive-source (shallow) into \$TL_SRC..."
        git clone --depth 1 "\$TL_URL" "\$TL_SRC"
        git -C "\$TL_SRC" rev-parse HEAD > "\$TL_REF_FILE"
        echo "Pinned upstream commit written to texlive-source.ref (commit this file)."
    fi
elif [ ! -f "\$TL_REF_FILE" ]; then
    git -C "\$TL_SRC" rev-parse HEAD > "\$TL_REF_FILE"
    echo "Recorded existing texlive-source commit in texlive-source.ref (commit this file)."
fi
./scripts/link_hooks.sh
cd "$BuildUnix"
"$RootUnix/texlive-source/configure" \
    --disable-all-pkgs \
    --enable-pdftex \
    --disable-native-texlive-build \
    --disable-shared \
    --without-x \
    --disable-ipc \
    CPPFLAGS="-I$RootUnix/engine/include -I$RootUnix/engine/src" \
    CFLAGS="-g -O2" \
    CXXFLAGS="-g -O2"
"@

Write-Host "Windows configuration complete in $BuildDir"
