/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 Yufeng Shen */
/*
 * profiler.h — Milestone 1 per-page timing & state profiler for Incremental PdfTeX.
 *
 * Activated when environment variable TEXEDITOR_PROFILE=1 is set.
 */

#ifndef TEXEDITOR_PROFILER_H
#define TEXEDITOR_PROFILER_H

#ifdef __cplusplus
extern "C" {
#endif

/* Internal C hooks called from utils.c */
void texeditor_on_start(void);
void texeditor_on_shipout_begin(boolean shipping_page);
void texeditor_on_shipout_end(boolean shipping_page);
void texeditor_on_finish(void);

/* WEB hook declared in pdftex.defines & ptexlib.h (called after output routine) */
void texeditorafteroutput(void);

#ifdef __cplusplus
}
#endif

#endif /* TEXEDITOR_PROFILER_H */
