# TeXEditor Incremental Engine (Corresponding Source)

This repository contains the **open-source Corresponding Source** for the TeXEditor incremental `pdfTeX` engine and WebAssembly compiler targets (`pdftex`, `pdftex.wasm`, and `bibtex.wasm`).

> **Try the live web app:** https://texeditor-web.texeditor-beta.workers.dev/

## What Is Included

```text
.
├── LICENSE                        # GNU Affero General Public License v3.0 (AGPLv3)
├── NOTICE                         # Upstream copyright & Section 5(a) modification notice
├── texlive-source.ref             # Pinned upstream TeX Live commit (73900753804455f80d9e04cbed39eea2b415968e)
├── engine/
│   ├── LICENSE                    # GNU AGPLv3
│   ├── include/                   # Incremental engine C headers (AGPL-3.0-or-later)
│   ├── src/                       # Arena CoW, VFS, display-list & IPC engine (AGPL-3.0-or-later)
│   └── tl-hooks/                  # Patched upstream Web2C / pdfTeX files (GPL-2.0-or-later)
└── scripts/                       # Native (macOS/Linux/Win32) & Emscripten WASM build scripts
```

## Licensing

- **TeXEditor Engine & Build Scripts (`engine/src/`, `engine/include/`, `scripts/`):** Licensed under the **GNU Affero General Public License v3.0 or later (`AGPL-3.0-or-later`)**. See [LICENSE](LICENSE) and [engine/LICENSE](engine/LICENSE).
- **Modified Upstream `pdfTeX` / TeX Live Hooks (`engine/tl-hooks/`):** Retain their original upstream copyright headers and `GPL-2.0-or-later` notices (see [NOTICE](NOTICE)). Per Donald E. Knuth / e-TeX / TeX Live conventions, upstream `pdftex.web` is left untouched and Web2C modifications live in `engine/tl-hooks/pdftexdir/pdftex.ch`.
- **Combined Engine Binaries:** Combined under `AGPL-3.0-or-later` via GNU GPLv3 Section 13 compatibility with `GPL-2.0-or-later`.
- **Upstream Attribution:** Built on **TeX** (Donald E. Knuth), **e-TeX** (Peter Breitenlohner & NTS), **pdfTeX** (Han The Thanh), and **TeX Live** (`https://github.com/TeX-Live/texlive-source.git`, commit `73900753804455f80d9e04cbed39eea2b415968e`).

## Build Instructions

All build scripts automatically fetch the pinned upstream TeX Live commit from `texlive-source.ref` and symlink `engine/tl-hooks/` into `texlive-source/texk/web2c/`.

### 1. Native Desktop (macOS / Linux)

Prerequisites: C/C++ toolchain (`clang`/`gcc`), `make`, `perl`, `python3`, `git`, `bison`, `flex`, `m4`, plus a local TeX Live runtime (`.cls`, `.sty`, `.tfm`).

```bash
./scripts/configure_pdftex.sh
./scripts/rebuild_pdftex.sh
```

Outputs: `build/pdftex-debug/texk/web2c/pdftex`.

### 2. Native Windows (MSYS2 UCRT64 / MinGW-w64)

Prerequisites: MSYS2 toolchain (`mingw-w64-ucrt-x86_64-gcc`, `binutils`, `make`, `autoconf`, `automake`, `perl`, `bison`, `flex`, `m4`, `git`).

```powershell
powershell -ExecutionPolicy Bypass -File scripts/configure_pdftex_win32.ps1
powershell -ExecutionPolicy Bypass -File scripts/rebuild_pdftex_win32.ps1
```

Outputs: `build/pdftex-win32/texk/web2c/pdftex.exe`.

### 3. WebAssembly (`pdftex.wasm` & `bibtex.wasm`)

Prerequisites:
1. Build native host Web2C tools first (`./scripts/rebuild_pdftex.sh`) or have system TeX Live `tangle`, `ctangle`, `tie` on `PATH`.
2. Install Emscripten SDK locally:

```bash
./scripts/setup_emsdk.sh
./scripts/configure_pdftex_wasm.sh
./scripts/rebuild_pdftex_wasm.sh
```

Outputs `pdftex.js`, `pdftex.wasm`, `bibtex.js`, and `bibtex.wasm` into `build/wasm-out/` (or set `OUT_DIR=/custom/path` to override).

### Cleaning Up

```bash
./scripts/clean.sh            # Remove build/pdftex-debug and stale *.fmt
./scripts/clean.sh --unlink   # Restore upstream files in texlive-source/ from .orig backups
./scripts/clean.sh --all      # Also remove texlive-source/
```
