/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 Yufeng Shen */
/*
 * texeditor_engine.c — single entry point that compiles the TeXEditor
 * incremental engine into pdftex.
 *
 * This file is #included at the end of texlive-source/texk/web2c/pdftexdir/utils.c
 * (tracked copy: engine/tl-hooks/pdftexdir/utils.c), so it is compiled as part of
 * pdftex and sees pdftex's globals (mem[], eqtb[], ...) through utils.c's headers.
 *
 * Rules:
 *  - Prefix every global symbol with `texeditor` / `TEXEDITOR_` to avoid clashes
 *    with utils.c and other pdftex code (everything shares one translation unit).
 *  - Hooks called from WEB (declared in pdftex.defines) must use the
 *    underscore-free name tangle generates, e.g. texeditor_ship_out -> texeditorshipout.
 *
 * Add engine modules below as they are written, e.g.:
 *   #include "profiler.c"
 *   #include "arena_cow.c"
 *   #include "vfs_aux.c"
 *   #include "display_list.c"
 *   #include "worker_ipc.c"
 */

#include "profiler.c"
#include "vfs_aux.c"
#include "src_tag_tracker.c"
#include "display_list.c"
#include "sync_solver.c"
#include "arena_cow.c"
#include "pdf_incremental.c"
#include "worker_ipc.c"


