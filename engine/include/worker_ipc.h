/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 Yufeng Shen */
#ifndef TEXEDITOR_WORKER_IPC_H
#define TEXEDITOR_WORKER_IPC_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Check if persistent worker mode is requested via TEXEDITOR_WORKER=1 */
int texeditor_is_worker_enabled(void);

/* Enter persistent worker IPC loop on stdin/stdout (or park WASM runtime) */
void texeditor_worker_ipc_loop(void);

/* Dispatch a single NDJSON worker command line (returns 1 on exit, 0 otherwise) */
int texeditor_worker_dispatch_line(const char *raw_line);

/* Execute incremental re-typeset of target_page from its baseline checkpoint */
int texeditor_worker_retypeset_page(int target_page, double *out_retypeset_ms,
                                    double *out_restore_us, int *out_converged);

/* Hook called from WEB jump_out() before fatal process termination */
void texeditoronjumpout(void);

#ifdef __cplusplus
}
#endif

#endif /* TEXEDITOR_WORKER_IPC_H */
