# SPDX-License-Identifier: AGPL-3.0-or-later
# Copyright (C) 2026 Yufeng Shen
# Build native Windows pdftex.exe via MSYS2 MinGW-w64
$ErrorActionPreference = "Stop"

$RootDir = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$BuildDir = Join-Path $RootDir "build\pdftex-win32"

$BashExe = @("C:\msys64\usr\bin\bash.exe", "bash.exe") | Where-Object { Get-Command $_ -ErrorAction SilentlyContinue } | Select-Object -First 1
if (-not $BashExe) {
    throw "MSYS2 bash.exe not found."
}

$RootUnix = (& $BashExe -lc "cygpath -u '$RootDir'").Trim()
$BuildUnix = (& $BashExe -lc "cygpath -u '$BuildDir'").Trim()

if (-not (Test-Path (Join-Path $BuildDir "Makefile"))) {
    & (Join-Path $PSScriptRoot "configure_pdftex_win32.ps1")
}

& $BashExe -lc @"
set -euo pipefail
export PATH="/ucrt64/bin:/mingw64/bin:/usr/bin:/bin:\$PATH"
JOBS="\$(nproc 2>/dev/null || echo 4)"
cd "$RootUnix"
./scripts/link_hooks.sh
if [ ! -f "$BuildUnix/.toplevel-built" ]; then
    make -C "$BuildUnix" -j"\$JOBS"
    touch "$BuildUnix/.toplevel-built"
fi
UTILS_C="$RootUnix/engine/tl-hooks/pdftexdir/utils.c"
if [ -f "\$UTILS_C" ] && [ -n "\$(find "$RootUnix/engine/src" "$RootUnix/engine/include" -type f -newer "\$UTILS_C" 2>/dev/null)" ]; then
    touch "\$UTILS_C"
fi
make -C "$BuildUnix/texk/web2c" -j"\$JOBS" pdftex.exe
"@

Write-Host "Built: $(Join-Path $BuildDir 'texk\web2c\pdftex.exe')"
