/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 Yufeng Shen */
/*
 * profiler.c — Milestone 1 per-page timing & engine state profiler.
 *
 * Included via engine/src/texeditor_engine.c at the bottom of pdftexdir/utils.c.
 * Set environment variable TEXEDITOR_PROFILE=1 to print a per-page latency
 * and state report to stderr.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "texeditor_platform.h"
#include "profiler.h"
#include "vfs_aux.h"
#include "web2c_bridge.h"

#define TEXEDITOR_MAX_PROFILED_PAGES 4096

typedef struct {
    int page_num;
    int src_line;
    int contrib_nodes;
    int save_ptr_val;
    int font_ptr_val;
    int cs_count_val;
    int obj_ptr_val;
    int mem_words_used;
    double typeset_us;
    double shipout_us;
} texeditor_page_stat_t;

static int texeditor_profile_enabled = -1;
static uint64_t texeditor_t_start_ns = 0;
static uint64_t texeditor_t_last_boundary_ns = 0;
static uint64_t texeditor_t_shipout_begin_ns = 0;
static uint64_t texeditor_t_shipout_end_ns = 0;

static texeditor_page_stat_t texeditor_page_stats[TEXEDITOR_MAX_PROFILED_PAGES];
static int texeditor_page_stat_count = 0;

static uint64_t texeditor_now_ns(void)
{
    return texeditor_monotonic_ns();
}

static int texeditor_is_profile_enabled(void)
{
    if (texeditor_profile_enabled < 0) {
        const char *env = getenv("TEXEDITOR_PROFILE");
        texeditor_profile_enabled = (env != NULL && env[0] != '\0' && env[0] != '0') ? 1 : 0;
    }
    return texeditor_profile_enabled;
}

/* Count leftover vertical nodes sitting in contrib_head (memtop - 1) */
static int texeditor_count_contrib_nodes(void)
{
    int count = 0;
    if (zmem == NULL || memtop <= 0) {
        return 0;
    }
    halfword p = zmem[memtop - 1].hh.v.RH;
    while (p != TEXEDITOR_NULL && count < 100000) {
        count++;
        p = zmem[p].hh.v.RH;
    }
    return count;
}

void texeditor_on_start(void)
{
    texeditor_vfs_on_start();
    if (!texeditor_is_profile_enabled()) {
        return;
    }
    texeditor_t_start_ns = texeditor_now_ns();
    texeditor_t_last_boundary_ns = texeditor_t_start_ns;
    texeditor_page_stat_count = 0;
}

void texeditor_on_shipout_begin(boolean shipping_page)
{
    texeditor_vfs_on_shipout_begin(shipping_page);
    if (!shipping_page || !texeditor_is_profile_enabled()) {
        return;
    }
    texeditor_t_shipout_begin_ns = texeditor_now_ns();
}

void texeditor_on_shipout_end(boolean shipping_page)
{
    texeditor_vfs_on_shipout_end(shipping_page);
    if (!shipping_page || !texeditor_is_profile_enabled()) {
        return;
    }
    texeditor_t_shipout_end_ns = texeditor_now_ns();
}

/*
 * Called from pdftex.ch right after a page's output routine finishes
 * (both default ship_out and user \output routine after pop_nest).
 * This is the exact Checkpoint C_{P+1} boundary in build_page().
 */
void texeditorafteroutput(void)
{
    texeditor_vfs_on_after_output();
    texeditor_arena_on_after_output();
    if (!texeditor_is_profile_enabled()) {
        return;
    }
    uint64_t now_ns = texeditor_now_ns();
    if (texeditor_page_stat_count < TEXEDITOR_MAX_PROFILED_PAGES &&
        texeditor_t_shipout_begin_ns >= texeditor_t_last_boundary_ns) {
        texeditor_page_stat_t *st = &texeditor_page_stats[texeditor_page_stat_count++];
        st->page_num = (int)totalpages;
        st->src_line = (int)line;
        st->contrib_nodes = texeditor_count_contrib_nodes();
        st->save_ptr_val = (int)saveptr;
        st->font_ptr_val = (int)fontptr;
        st->cs_count_val = (int)cscount;
        st->obj_ptr_val = (int)objptr;
        st->mem_words_used = (int)((lomemmax - memmin) + (memmax - himemmin));
        st->typeset_us = (double)(texeditor_t_shipout_begin_ns - texeditor_t_last_boundary_ns) / 1000.0;
        st->shipout_us = (double)(texeditor_t_shipout_end_ns - texeditor_t_shipout_begin_ns) / 1000.0;
    }
    texeditor_t_last_boundary_ns = now_ns;
}

void texeditor_on_finish(void)
{
    texeditor_vfs_on_finish();
    texeditor_arena_on_finish();
    if (!texeditor_is_profile_enabled() || texeditor_page_stat_count == 0) {
        return;
    }
    uint64_t finish_ns = texeditor_now_ns();
    double pdf_finish_us = (double)(finish_ns - texeditor_t_last_boundary_ns) / 1000.0;
    double total_job_us = (double)(finish_ns - texeditor_t_start_ns) / 1000.0;

    fprintf(stderr, "\n");
    fprintf(stderr, "====================================================================================================\n");
    fprintf(stderr, " TeXEditor Milestone 1 Profiler — Per-Page Checkpoint Boundary & Latency Report\n");
    fprintf(stderr, "====================================================================================================\n");
    fprintf(stderr, " %4s | %12s | %12s | %8s | %13s | %8s | %8s | %10s\n",
            "Page", "Typeset (us)", "Shipout (us)", "Src Line", "Contrib Nodes", "Fonts", "CS Count", "Mem Words");
    fprintf(stderr, "------+--------------+--------------+----------+---------------+----------+----------+--------------\n");

    double sum_typeset_after_p1_us = 0.0;
    double sum_shipout_after_p1_us = 0.0;
    int pages_after_p1 = 0;

    for (int i = 0; i < texeditor_page_stat_count; i++) {
        const texeditor_page_stat_t *st = &texeditor_page_stats[i];
        fprintf(stderr, " %4d | %12.1f | %12.1f | %8d | %13d | %8d | %8d | %10d%s\n",
                st->page_num,
                st->typeset_us,
                st->shipout_us,
                st->src_line,
                st->contrib_nodes,
                st->font_ptr_val,
                st->cs_count_val,
                st->mem_words_used,
                (i == 0) ? "  <-- includes preamble" : "");
        if (i > 0) {
            sum_typeset_after_p1_us += st->typeset_us;
            sum_shipout_after_p1_us += st->shipout_us;
            pages_after_p1++;
        }
    }

    fprintf(stderr, "----------------------------------------------------------------------------------------------------\n");
    fprintf(stderr, " Page 1 (Preamble + Page 1 Typeset) : %9.1f us (%6.2f ms)\n",
            texeditor_page_stats[0].typeset_us, texeditor_page_stats[0].typeset_us / 1000.0);
    if (pages_after_p1 > 0) {
        double avg_typeset = sum_typeset_after_p1_us / pages_after_p1;
        double avg_shipout = sum_shipout_after_p1_us / pages_after_p1;
        fprintf(stderr, " Avg Typeset per Page (Pages 2..%-3d): %9.1f us (%6.3f ms)  <-- Incremental re-typeset cost!\n",
                texeditor_page_stat_count, avg_typeset, avg_typeset / 1000.0);
        fprintf(stderr, " Avg pdf_ship_out (Pages 2..%-3d)    : %9.1f us (%6.3f ms)\n",
                texeditor_page_stat_count, avg_shipout, avg_shipout / 1000.0);
    }
    fprintf(stderr, " Final PDF Font Subset & XRef Write : %9.1f us (%6.2f ms)  <-- Bypassed during live preview!\n",
            pdf_finish_us, pdf_finish_us / 1000.0);
    fprintf(stderr, " Total Job Time                     : %9.1f us (%6.2f ms)\n",
            total_job_us, total_job_us / 1000.0);
    fprintf(stderr, "====================================================================================================\n\n");
}
