/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 Yufeng Shen */
/*
 * worker_ipc.c — Milestone 5 Persistent Worker IPC Loop & Real-Time Sync
 *
 * Implements:
 *   1. Persistent worker IPC loop over stdin/stdout using newline-delimited JSON (NDJSON).
 *   2. Fast in-memory incremental re-typeset (<5 ms target, typically 1.5–2.5 ms)
 *      with hardware CoW checkpoint rollback (<0.1 ms) and 1-page convergence early halt.
 *   3. Bidirectional click-to-source and cursor-to-preview coordinate synchronization.
 *   4. Multi-page display list caching and instant retrieval.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <setjmp.h>

#include "texeditor_platform.h"
#include "worker_ipc.h"
#include "vfs_aux.h"
#include "arena_cow.h"
#include "display_list.h"
#include "pdf_incremental.h"
#include "web2c_bridge.h"

#define TEXEDITOR_IPC_MAX_LINE (1024 * 1024)
#define TEXEDITOR_SYNC_REBUILD_MAX_PAGES 32

static int texeditor_sync_rebuild_max_pages(void)
{
    static int cached = -2;
    if (cached == -2) {
        const char *env = getenv("TEXEDITOR_SYNC_REBUILD_MAX_PAGES");
        if (env && env[0] != '\0') {
            char *end = NULL;
            long v = strtol(env, &end, 10);
            cached = (end != env && v >= 0) ? (int)v : TEXEDITOR_SYNC_REBUILD_MAX_PAGES;
        } else {
            cached = TEXEDITOR_SYNC_REBUILD_MAX_PAGES;
        }
    }
    return cached;
}

static int texeditor_defer_aux_rebuild(void)
{
    static int cached = -1;
    if (cached < 0) {
        const char *env = getenv("TEXEDITOR_DEFER_AUX_REBUILD");
        cached = (env && env[0] == '1') ? 1 : 0;
    }
    return cached;
}

static uint64_t texeditor_worker_now_ns(void)
{
    return texeditor_monotonic_ns();
}

int texeditor_is_worker_enabled(void)
{
    const char *e = getenv("TEXEDITOR_WORKER");
    return (e && *e && *e != '0') ? 1 : 0;
}

/*
 * Simple, robust in-situ JSON field extractors (zero external dependencies)
 */
static const char *json_skip_whitespace(const char *p)
{
    while (*p && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) {
        p++;
    }
    return p;
}

static const char *json_find_key(const char *json, const char *key)
{
    if (!json || !key) return NULL;
    size_t klen = strlen(key);
    const char *p = json_skip_whitespace(json);
    int depth = (*p == '{') ? 0 : 1;
    int in_string = 0;

    while (*p) {
        if (in_string) {
            if (*p == '\\' && p[1] != '\0') {
                p += 2;
                continue;
            }
            if (*p == '"') {
                in_string = 0;
            }
            p++;
            continue;
        }
        if (*p == '{' || *p == '[') {
            depth++;
            p++;
            continue;
        }
        if (*p == '}' || *p == ']') {
            if (depth > 0) depth--;
            if (depth == 0) break;
            p++;
            continue;
        }
        if (*p == '"') {
            if (depth == 1) {
                const char *s = p + 1;
                if (strncmp(s, key, klen) == 0 && s[klen] == '"') {
                    const char *after = json_skip_whitespace(s + klen + 1);
                    if (*after == ':') {
                        return json_skip_whitespace(after + 1);
                    }
                }
            }
            in_string = 1;
            p++;
            continue;
        }
        p++;
    }
    return NULL;
}

static int json_get_string(const char *json, const char *key, char *out, size_t max_len)
{
    const char *val = json_find_key(json, key);
    if (!val || *val != '"') return -1;
    val++;
    size_t idx = 0;
    while (*val && *val != '"' && idx + 1 < max_len) {
        if (*val == '\\' && *(val + 1)) {
            val++;
            switch (*val) {
                case 'n': out[idx++] = '\n'; break;
                case 'r': out[idx++] = '\r'; break;
                case 't': out[idx++] = '\t'; break;
                case '\\': out[idx++] = '\\'; break;
                case '"': out[idx++] = '"'; break;
                default: out[idx++] = *val; break;
            }
        } else {
            out[idx++] = *val;
        }
        val++;
    }
    out[idx] = '\0';
    return (*val == '"') ? 0 : -1;
}

static int json_get_int(const char *json, const char *key, int *out_val)
{
    const char *val = json_find_key(json, key);
    if (!val) return -1;
    char *end = NULL;
    long v = strtol(val, &end, 10);
    if (end == val) return -1;
    if (out_val) *out_val = (int)v;
    return 0;
}

static int json_get_int32(const char *json, const char *key, int32_t *out_val)
{
    const char *val = json_find_key(json, key);
    if (!val) return -1;
    char *end = NULL;
    long v = strtol(val, &end, 10);
    if (end == val) return -1;
    if (out_val) *out_val = (int32_t)v;
    return 0;
}

static const char *texeditor_worker_get_main_tex_file(void)
{
    for (int i = 0; i < texeditor_vfs_file_count; i++) {
        if (!texeditor_vfs_files[i].in_use) continue;
        const char *name = texeditor_vfs_files[i].name;
        size_t len = strlen(name);
        if (len >= 4 && strcmp(name + len - 4, ".tex") == 0) {
            return name;
        }
    }
    return NULL;
}

static jmp_buf texeditor_retypeset_abort_env;
static volatile int texeditor_can_abort_jmp = 0;
static volatile int texeditor_in_c0_rebuild = 0;

void texeditoronjumpout(void)
{
    if (texeditor_can_abort_jmp &&
        (texeditor_is_retypesetting || texeditor_in_c0_rebuild || texeditor_fast_forward_target_cp > 0)) {
        texeditor_can_abort_jmp = 0;
        longjmp(texeditor_retypeset_abort_env, 1);
    }
}

static int texeditor_worker_fast_forward_to(int target_cp, double *out_restore_us)
{
    if (target_cp <= 1 || texeditor_checkpoint_is_valid(target_cp)) {
        return 0;
    }

    int anchor_p = texeditor_find_anchor_checkpoint_before(target_cp);
    double lat_us = 0.0;
    if (texeditor_restore_checkpoint(anchor_p, &lat_us) != 0) {
        return -1;
    }
    if (out_restore_us) {
        *out_restore_us += lat_us;
    }

    const unsigned char saved_selector = selector;
    const unsigned char saved_interaction = interaction;
    volatile int aborted = 0;
    int min_keep = (target_cp > 3) ? (target_cp - 3) : 1;

    texeditor_is_retypesetting = 0;
    texeditor_pdf_set_discard_mode(1);
    texeditor_cow_set_fast_forward_mode(min_keep, target_cp);
    errorcount = 0;
    history = 0;
    haltingonerrorp = false;

    if (setjmp(texeditor_retypeset_abort_env) == 0) {
        texeditor_can_abort_jmp = 1;
        if (setjmp(texeditor_main_control_done_env) == 0) {
            maincontrol();
        } else {
            curlevel = 1;
            curgroup = 0;
            condptr = TEXEDITOR_NULL;
            openparens = 0;
        }
    } else {
        aborted = 1;
    }

    texeditor_can_abort_jmp = 0;
    texeditor_cow_set_fast_forward_mode(0, 0);
    texeditor_pdf_set_discard_mode(0);

    selector = saved_selector;
    interaction = saved_interaction;
    errorcount = 0;
    history = 0;
    haltingonerrorp = false;

    if (aborted) {
        double err_lat = 0.0;
        texeditor_restore_checkpoint(anchor_p, &err_lat);
        return -1;
    }
    return texeditor_checkpoint_is_valid(target_cp) ? 0 : -1;
}

static int texeditor_worker_run_c0_fixed_point(int *out_passes, double *out_restore_us)
{
    if (!texeditor_has_c0_checkpoint()) {
        return -1;
    }

    double total_restore_us = 0.0;
    int passes = 0;

    for (int pass = 1; pass <= 3; pass++) {
        passes = pass;
        texeditor_vfs_prepare_c0_pass();

        double lat_us = 0.0;
        if (texeditor_restore_checkpoint(0, &lat_us) != 0) {
            return -1;
        }
        total_restore_us += lat_us;

        if (texeditor_is_pdf_mode()) {
            texeditor_pdf_prepare_full_rebuild();
            texeditor_vfs_reset_image_groups();
        }

        texeditor_invalidate_checkpoints_from(1);
        texeditor_invalidate_cached_pages_after(0);

        const unsigned char saved_selector = selector;
        const unsigned char saved_interaction = interaction;
        volatile int aborted = 0;

        texeditor_is_retypesetting = 0;
        texeditor_in_c0_rebuild = 1;
        texeditor_retypeset_target_page = 0;
        texeditor_retypeset_converged = 0;
        errorcount = 0;
        history = 0;
        haltingonerrorp = false;

        if (setjmp(texeditor_retypeset_abort_env) == 0) {
            texeditor_can_abort_jmp = 1;
            maincontrol();
        } else {
            aborted = 1;
        }
        texeditor_can_abort_jmp = 0;
        texeditor_in_c0_rebuild = 0;

        selector = saved_selector;
        interaction = saved_interaction;
        errorcount = 0;
        history = 0;
        haltingonerrorp = false;

        if (aborted) {
            double err_lat = 0.0;
            if (texeditor_is_pdf_mode()) {
                texeditor_pdf_abort_current_delta();
            }
            texeditor_restore_checkpoint(0, &err_lat);
            return -1;
        }

        int final_total = (int)totalpages;
        if (final_total >= 1) {
            texeditor_invalidate_cached_pages_after(final_total);
            texeditor_invalidate_checkpoints_after(final_total);
        }

        int aux_changed = texeditor_vfs_any_aux_changed_full_pass(final_total);
        texeditor_vfs_commit_aux_baseline();
        if (!aux_changed) {
            break;
        }
    }

    if (texeditor_is_pdf_mode()) {
        texeditorfinishpdfproc();
        texeditor_pdf_emit_base_ready_event(1);
    }

    texeditor_arena_ensure_active_keyframe();
    if (out_passes) *out_passes = passes;
    if (out_restore_us) *out_restore_us += total_restore_us;
    return 0;
}

static int texeditor_worker_run_sequential_pdf_rebuild(int start_page, int *out_actual_start,
                                                       double *out_restore_us)
{
    if (start_page < 1) start_page = 1;
    while (start_page > 1) {
        const texeditor_checkpoint_t *cp = texeditor_get_cp(start_page);
        if (cp != NULL && cp->valid && cp->pdf_gone_pos != (size_t)-1) {
            break;
        }
        start_page--;
    }

    const texeditor_checkpoint_t *start_cp = texeditor_get_cp(start_page);
    if (start_cp == NULL || !start_cp->valid ||
        start_cp->pdf_gone_pos == (size_t)-1) {
        if (out_actual_start) *out_actual_start = 1;
        return texeditor_worker_run_c0_fixed_point(NULL, out_restore_us);
    }

    size_t rewind_pos = start_cp->pdf_gone_pos;
    double lat_us = 0.0;
    if (texeditor_restore_checkpoint(start_page, &lat_us) != 0) {
        if (out_actual_start) *out_actual_start = 1;
        return texeditor_worker_run_c0_fixed_point(NULL, out_restore_us);
    }
    if (out_restore_us) *out_restore_us += lat_us;

    texeditor_pdf_rewind_to(rewind_pos);
    texeditor_invalidate_checkpoints_from(start_page + 1);
    texeditor_invalidate_cached_pages_after(start_page - 1);

    const unsigned char saved_selector = selector;
    const unsigned char saved_interaction = interaction;
    volatile int aborted = 0;

    texeditor_is_retypesetting = 0;
    texeditor_in_c0_rebuild = 1;
    texeditor_retypeset_target_page = 0;
    texeditor_retypeset_converged = 0;
    errorcount = 0;
    history = 0;
    haltingonerrorp = false;

    if (setjmp(texeditor_retypeset_abort_env) == 0) {
        texeditor_can_abort_jmp = 1;
        maincontrol();
    } else {
        aborted = 1;
    }
    texeditor_can_abort_jmp = 0;
    texeditor_in_c0_rebuild = 0;

    selector = saved_selector;
    interaction = saved_interaction;
    errorcount = 0;
    history = 0;
    haltingonerrorp = false;

    if (aborted) {
        double err_lat = 0.0;
        texeditor_pdf_abort_current_delta();
        texeditor_restore_checkpoint(start_page, &err_lat);
        return -1;
    }

    int final_total = (int)totalpages;
    if (final_total >= 1) {
        texeditor_invalidate_cached_pages_after(final_total);
        texeditor_invalidate_checkpoints_after(final_total);
    }

    if (texeditor_vfs_any_aux_changed_full_pass(final_total) && texeditor_has_c0_checkpoint()) {
        if (out_actual_start) *out_actual_start = 1;
        return texeditor_worker_run_c0_fixed_point(NULL, out_restore_us);
    }

    texeditor_vfs_commit_aux_baseline();
    texeditorfinishpdfproc();
    texeditor_pdf_emit_base_ready_event(start_page);
    texeditor_arena_ensure_active_keyframe();
    if (out_actual_start) *out_actual_start = start_page;
    return 0;
}

/*
 * Incremental re-typeset rolling back to C_{rollback_page} and typesetting
 * through target_page:
 *   1. Hardware CoW rollback to C_{rollback_page} in <0.1 ms.
 *   2. Re-runs maincontrol() with 1-page convergence detection at target_page.
 *   3. Extracts refreshed display list in ~14 us.
 *   4. Safely intercepts fatal jump_out() (e.g. stack/capacity overflow on
 *      transient incomplete TeX) and rolls back cleanly without killing worker.
 */
static int texeditor_worker_retypeset_range(int rollback_page, int target_page,
                                            double *out_retypeset_ms,
                                            double *out_restore_us, int *out_converged)
{
    uint64_t t_start = texeditor_worker_now_ns();
    double restore_us = 0.0;

    if (rollback_page < 1) rollback_page = 1;
    if (target_page < rollback_page) target_page = rollback_page;

    if (rollback_page > 1 && !texeditor_checkpoint_is_valid(rollback_page)) {
        if (texeditor_worker_fast_forward_to(rollback_page, &restore_us) != 0) {
            return -1;
        }
    }

    double rb_us = 0.0;
    if (texeditor_restore_checkpoint(rollback_page, &rb_us) != 0) {
        return -1;
    }
    restore_us += rb_us;

    if (texeditor_is_pdf_mode() && texeditor_pdf_has_base()) {
        texeditor_pdf_begin_page_delta(rollback_page, target_page);
    }

    const unsigned char saved_selector = selector;
    const unsigned char saved_interaction = interaction;
    volatile int aborted = 0;

    texeditor_dl_begin_retypeset();
    texeditor_is_retypesetting = 1;
    texeditor_retypeset_target_page = target_page;
    texeditor_retypeset_converged = 0;
    errorcount = 0;
    history = 0;
    haltingonerrorp = false;

    if (setjmp(texeditor_retypeset_abort_env) == 0) {
        texeditor_can_abort_jmp = 1;
        if (setjmp(texeditor_main_control_done_env) == 0) {
            maincontrol();
            /* maincontrol() completed to \end{document}: final document end reached */
            int final_total = (int)totalpages;
            if (final_total >= 1) {
                texeditor_invalidate_cached_pages_after(final_total);
                texeditor_invalidate_checkpoints_after(final_total);
                if (texeditor_is_pdf_mode() && texeditor_pdf_has_base() &&
                    final_total != texeditor_pdf_get_base_total_pages()) {
                    texeditor_pdf_mark_page_count_mismatch();
                }
            }
            texeditor_retypeset_converged = 1;
        } else {
            curlevel = 1;
            curgroup = 0;
            condptr = TEXEDITOR_NULL;
            openparens = 0;
        }
    } else {
        aborted = 1;
    }

    texeditor_can_abort_jmp = 0;
    texeditor_is_retypesetting = 0;

    if (aborted) {
        double abort_restore_us = 0.0;
        if (texeditor_is_pdf_mode()) {
            texeditor_pdf_abort_current_delta();
        }
        texeditor_restore_checkpoint(rollback_page, &abort_restore_us);
        texeditor_dl_abort_retypeset();
        texeditor_retypeset_converged = 1;
    }

    selector = saved_selector;
    interaction = saved_interaction;
    errorcount = 0;
    history = 0;
    haltingonerrorp = false;

    uint64_t t_end = texeditor_worker_now_ns();
    double total_ms = (double)(t_end - t_start) / 1000000.0;

    if (out_retypeset_ms) *out_retypeset_ms = total_ms;
    if (out_restore_us) *out_restore_us = restore_us;
    if (out_converged) *out_converged = texeditor_retypeset_converged;

    return aborted ? -1 : 0;
}

int texeditor_worker_retypeset_page(int target_page, double *out_retypeset_ms,
                                    double *out_restore_us, int *out_converged)
{
    return texeditor_worker_retypeset_range(target_page, target_page,
                                            out_retypeset_ms, out_restore_us, out_converged);
}

static const texeditor_display_list_t *texeditor_worker_reextract_page(int page)
{
    if (page < 1 || !texeditor_dl_has_page_summary(page)) {
        return NULL;
    }

    double ff_us = 0.0;
    if (page > 1 && !texeditor_checkpoint_is_valid(page)) {
        if (texeditor_worker_fast_forward_to(page, &ff_us) != 0) {
            return NULL;
        }
    }

    double rb_us = 0.0;
    if (texeditor_restore_checkpoint(page, &rb_us) != 0) {
        return NULL;
    }

    const unsigned char saved_selector = selector;
    const unsigned char saved_interaction = interaction;
    volatile int aborted = 0;

    texeditor_dl_begin_retypeset();
    texeditor_pdf_set_discard_mode(1);
    texeditor_reextract_only = 1;
    texeditor_is_retypesetting = 1;
    texeditor_retypeset_target_page = page;
    texeditor_retypeset_converged = 0;
    errorcount = 0;
    history = 0;
    haltingonerrorp = false;

    if (setjmp(texeditor_retypeset_abort_env) == 0) {
        texeditor_can_abort_jmp = 1;
        if (setjmp(texeditor_main_control_done_env) == 0) {
            maincontrol();
        } else {
            curlevel = 1;
            curgroup = 0;
            condptr = TEXEDITOR_NULL;
            openparens = 0;
        }
    } else {
        aborted = 1;
    }

    texeditor_can_abort_jmp = 0;
    texeditor_is_retypesetting = 0;
    texeditor_reextract_only = 0;
    texeditor_pdf_set_discard_mode(0);

    if (aborted) {
        double abort_us = 0.0;
        texeditor_restore_checkpoint(page, &abort_us);
        texeditor_dl_abort_retypeset();
    }

    selector = saved_selector;
    interaction = saved_interaction;
    errorcount = 0;
    history = 0;
    haltingonerrorp = false;

    return texeditor_get_page_display_list(page);
}

static const texeditor_display_list_t *texeditor_ensure_page_display_list(int page)
{
    const texeditor_display_list_t *dl = texeditor_get_page_display_list(page);
    if (dl != NULL) return dl;
    return texeditor_worker_reextract_page(page);
}

static void texeditor_emit_preview_location_json(FILE *out, int rc, int out_p,
                                                 const texeditor_display_glyph_t *g,
                                                 uint16_t fallback_fid, uint32_t char_off,
                                                 int as_event)
{
    uint32_t g_coff = (rc == 0 && g) ? TEXEDITOR_TAG_CHAR_OFF(g->src_tag) : 0;
    uint32_t g_moff = (rc == 0 && g) ? TEXEDITOR_TAG_MACRO_OFF(g->src_tag) : 0;
    uint16_t out_fid = (rc == 0 && g) ? TEXEDITOR_TAG_FILE_ID(g->src_tag) : 0;
    const char *out_fname = "";
    if (rc == 0 && out_fid > 0 && out_fid <= (uint16_t)texeditor_vfs_file_count &&
        texeditor_vfs_files[out_fid - 1].in_use) {
        out_fname = texeditor_basename(texeditor_vfs_files[out_fid - 1].name);
    }

    texeditor_display_glyph_t zero_g;
    if (!g) {
        memset(&zero_g, 0, sizeof(zero_g));
        g = &zero_g;
    }

    if (as_event) {
        fprintf(out, "\n{\"event\":\"preview_location\",");
    } else {
        fprintf(out, "{");
    }
    fprintf(out,
            "\"status\":%s,\"page\":%d,\"file_id\":%u,\"file\":\"%s\","
            "\"x_sp\":%d,\"y_sp\":%d,\"width_sp\":%d,\"height_sp\":%d,\"depth_sp\":%d,"
            "\"char_code\":%u,\"char_offset\":%u,\"macro_offset\":%u,\"role\":%u,\"group_id\":%u}",
            (rc == 0 ? "\"ok\"" : "\"not_found\""), out_p,
            (unsigned)out_fid, out_fname,
            (int)g->x_sp, (int)g->y_sp, (int)g->width_sp, (int)g->height_sp, (int)g->depth_sp,
            (unsigned)g->char_code, (unsigned)g_coff, (unsigned)g_moff,
            (unsigned)g->role, (unsigned)g->group_id);
}

/*
 * Dispatch a single NDJSON worker command line.
 * Returns 1 if "exit" was requested, 0 otherwise.
 */
int texeditor_worker_dispatch_line(const char *raw_line)
{
    if (raw_line == NULL) return 0;
    const char *line_buf = json_skip_whitespace(raw_line);
    if (*line_buf == '\0') return 0;

    static char cmd[64];
    static char file_name[512];
    static char *replacement = NULL;
    if (replacement == NULL) {
        replacement = (char *)malloc(65536);
        if (replacement == NULL) return 0;
    }

    if (json_get_string(line_buf, "command", cmd, sizeof(cmd)) != 0) {
        printf("\n{\"event\":\"error\",\"message\":\"missing command field\"}\n");
        fflush(stdout);
        return 0;
    }

    if (strcmp(cmd, "ping") == 0) {
            int total_pages = texeditor_get_total_pages();
            printf("\n{\"event\":\"pong\",\"status\":\"ok\",\"pages\":%d,\"total_pages\":%d}\n", total_pages, total_pages);
            fflush(stdout);
        } else if (strcmp(cmd, "get_status") == 0) {
            int total_pages = texeditor_get_total_pages();
            printf("\n{\"event\":\"status\",\"status\":\"ready\",\"pages\":%d,\"total_pages\":%d,\"arena_used_kb\":%zu,\"total_checkpoints\":%d,\"allocated_checkpoints\":%d,\"loaded_display_lists\":%d,\"max_pages\":%d,\"edit_log_len\":%u}\n",
                   total_pages, total_pages, texeditor_arena_used_size / 1024, texeditor_total_checkpoints,
                   texeditor_get_allocated_checkpoints(), texeditor_dl_get_loaded_cache_count(), TEXEDITOR_MAX_CHECKPOINTS,
                   (unsigned)texeditor_dl_get_edit_seq());
            fflush(stdout);
        } else if (strcmp(cmd, "get_page") == 0) {
            int page = 1;
            json_get_int(line_buf, "page", &page);
            if (page < 1) page = 1;
            const texeditor_display_list_t *dl = texeditor_ensure_page_display_list(page);
            int total_pages = texeditor_get_total_pages();
            printf("\n{\"event\":\"page\",\"page\":%d,\"pages\":%d,\"total_pages\":%d,\"display_list\":", page, total_pages, total_pages);
            texeditor_serialize_display_list_json_compact(stdout, dl);
            printf("}\n");
            fflush(stdout);
        } else if (strcmp(cmd, "edit") == 0) {
            int page = 1;
            json_get_int(line_buf, "target_page", &page);
            if (page < 1) page = 1;

            file_name[0] = '\0';
            json_get_string(line_buf, "file", file_name, sizeof(file_name));
            if (file_name[0] == '\0') {
                const char *main_tex = texeditor_worker_get_main_tex_file();
                if (main_tex) {
                    strncpy(file_name, main_tex, sizeof(file_name) - 1);
                }
            }

            int vfs_idx = texeditor_vfs_find_file(file_name);
            int patched = 0;
            int has_real_edit = 0;
            int offset = -1, del_len = 0, cursor_off = -1;
            json_get_int(line_buf, "offset", &offset);
            json_get_int(line_buf, "length", &del_len);
            json_get_int(line_buf, "cursor_offset", &cursor_off);
            if (del_len < 0) del_len = 0;

            /* Check if full content is provided; if so, diff against existing VFS buffer
             * so checkpoint byte offsets are adjusted and edit offset is known. */
            const char *content_key = json_find_key(line_buf, "content");
            if (content_key != NULL && *content_key == '"') {
                char *new_content = (char *)malloc(TEXEDITOR_IPC_MAX_LINE);
                if (new_content) {
                    if (json_get_string(line_buf, "content", new_content, TEXEDITOR_IPC_MAX_LINE) == 0) {
                        size_t new_len = strlen(new_content);
                        if (vfs_idx >= 0 && texeditor_vfs_files[vfs_idx].in_use) {
                            const uint8_t *old_data = texeditor_vfs_files[vfs_idx].data;
                            size_t old_len = texeditor_vfs_files[vfs_idx].len;
                            size_t pfx = 0;
                            while (pfx < old_len && pfx < new_len && old_data[pfx] == (uint8_t)new_content[pfx]) {
                                pfx++;
                            }
                            size_t old_end = old_len;
                            size_t new_end = new_len;
                            while (old_end > pfx && new_end > pfx &&
                                   old_data[old_end - 1] == (uint8_t)new_content[new_end - 1]) {
                                old_end--;
                                new_end--;
                            }
                            size_t d_len = old_end - pfx;
                            size_t i_len = new_end - pfx;
                            if (d_len > 0 || i_len > 0) {
                                texeditor_vfs_patch_file(vfs_idx, pfx, d_len,
                                                         (const uint8_t *)(new_content + pfx), i_len);
                                if (offset < 0) offset = (int)pfx;
                                has_real_edit = 1;
                            }
                        } else {
                            texeditor_vfs_set_file(file_name, (const uint8_t *)new_content, new_len);
                            has_real_edit = 1;
                        }
                        patched = 1;
                    }
                    free(new_content);
                }
            }

            if (!patched && offset >= 0 && vfs_idx >= 0) {
                replacement[0] = '\0';
                json_get_string(line_buf, "replacement", replacement, 65536);
                size_t rep_len = strlen(replacement);
                if (del_len > 0 || rep_len > 0) {
                    texeditor_vfs_patch_file(vfs_idx, (size_t)offset, (size_t)del_len,
                                             (const uint8_t *)replacement, rep_len);
                    has_real_edit = 1;
                }
                patched = 1;
            }

            int rollback_page = page;
            if (has_real_edit && offset >= 0 && vfs_idx >= 0) {
                rollback_page = texeditor_find_checkpoint_for_offset(vfs_idx, (size_t)offset, page);
            }

            int target_retypeset_page = page;
            if (has_real_edit && vfs_idx >= 0 && offset >= 0) {
                int rendered_page = 0;
                texeditor_display_glyph_t dummy_g;
                if (texeditor_find_glyph_by_offset_ex(page, (uint16_t)(vfs_idx + 1), (uint32_t)offset, &rendered_page, &dummy_g) == 0 && rendered_page > 0) {
                    target_retypeset_page = rendered_page;
                } else {
                    target_retypeset_page = rollback_page;
                }
            }
            if (target_retypeset_page < rollback_page) {
                target_retypeset_page = rollback_page;
            }
            /* If the requested page is beyond the file being edited, clamp target to file's last page */
            if (vfs_idx >= 0) {
                int last_cp_for_file = texeditor_last_checkpoint_page_for_file(vfs_idx);
                if (last_cp_for_file > 0 && target_retypeset_page > last_cp_for_file) {
                    target_retypeset_page = last_cp_for_file;
                }
            }

            double retypeset_ms = 0.0, restore_us = 0.0;
            int converged = 0;
            int invalidate_from_page = 0;
            texeditor_last_edit_aux_changed = 0;
            texeditor_pdf_reset_last_edit_flags();
            texeditor_retypeset_edit_vfs_file_idx = vfs_idx;
            int rc = texeditor_worker_retypeset_range(rollback_page, target_retypeset_page,
                                                      &retypeset_ms, &restore_us, &converged);
            int total_pages = texeditor_get_total_pages();
            const char *pdf_mode = "none";
            char *delta_b64 = NULL;
            const char *delta_path = NULL;
            size_t delta_bytes = 0;

            int base_total_pages = texeditor_pdf_get_base_total_pages();
            int sync_max_pages = texeditor_sync_rebuild_max_pages();
            int allow_sync_full_rebuild =
                (base_total_pages <= sync_max_pages &&
                 total_pages <= sync_max_pages);
            int allow_sync_aux_rebuild = allow_sync_full_rebuild && !texeditor_defer_aux_rebuild();
            int needs_aux_rebuild = (texeditor_last_edit_aux_changed ||
                (texeditor_is_pdf_mode() && texeditor_pdf_last_edit_needs_c0_rebuild()));
            int needs_page_count_rebuild =
                (texeditor_is_pdf_mode() && texeditor_pdf_last_edit_page_count_mismatch());
            const char *reconcile_reason = "none";
            if (rc == 0) {
                if (needs_aux_rebuild && !allow_sync_aux_rebuild) {
                    reconcile_reason = "aux_changed";
                } else if (needs_page_count_rebuild && !allow_sync_full_rebuild) {
                    reconcile_reason = "page_count";
                }
            }

            if (rc == 0 && texeditor_is_pdf_mode()) {
                if (allow_sync_aux_rebuild && needs_aux_rebuild &&
                    texeditor_has_c0_checkpoint()) {
                    int c0_passes = 0;
                    uint64_t tc0_start = texeditor_worker_now_ns();
                    int c0_rc = texeditor_worker_run_c0_fixed_point(&c0_passes, &restore_us);
                    retypeset_ms += (double)(texeditor_worker_now_ns() - tc0_start) / 1000000.0;
                    total_pages = texeditor_get_total_pages();
                    if (c0_rc == 0) {
                        pdf_mode = "base";
                        converged = 1;
                        invalidate_from_page = 1;
                    } else {
                        rc = -1;
                        converged = 1;
                    }
                } else if (allow_sync_full_rebuild && needs_page_count_rebuild) {
                    int min_dirty = rollback_page;
                    int lowest_active = texeditor_pdf_get_lowest_active_delta_page();
                    if (lowest_active > 0 && lowest_active < min_dirty) {
                        min_dirty = lowest_active;
                    }
                    int actual_start = min_dirty;
                    uint64_t ts_start = texeditor_worker_now_ns();
                    int seq_rc = texeditor_worker_run_sequential_pdf_rebuild(min_dirty, &actual_start, &restore_us);
                    retypeset_ms += (double)(texeditor_worker_now_ns() - ts_start) / 1000000.0;
                    total_pages = texeditor_get_total_pages();
                    if (seq_rc == 0) {
                        pdf_mode = "base";
                        converged = 1;
                        invalidate_from_page = actual_start;
                    } else {
                        rc = -1;
                        converged = 1;
                    }
                } else {
                    texeditor_pdf_finish_delta_and_emit_fonts(target_retypeset_page);
                    if (texeditor_pdf_write_delta_payload_for_ipc(&delta_b64, &delta_path, &delta_bytes) > 0) {
                        pdf_mode = "delta";
                    }
                }
            } else if (rc == 0 && allow_sync_aux_rebuild &&
                       texeditor_last_edit_aux_changed && texeditor_has_c0_checkpoint()) {
                int c0_passes = 0;
                uint64_t tc0_start = texeditor_worker_now_ns();
                int c0_rc = texeditor_worker_run_c0_fixed_point(&c0_passes, &restore_us);
                retypeset_ms += (double)(texeditor_worker_now_ns() - tc0_start) / 1000000.0;
                total_pages = texeditor_get_total_pages();
                if (c0_rc == 0) {
                    converged = 1;
                    invalidate_from_page = 1;
                } else {
                    rc = -1;
                    converged = 1;
                }
            }
            if (rc != 0) {
                converged = 1;
            }
            int ripple_next = (!converged && target_retypeset_page + 1 < TEXEDITOR_MAX_CHECKPOINTS) ? (target_retypeset_page + 1) : 0;
            if (ripple_next > total_pages) total_pages = ripple_next;
            if (target_retypeset_page > total_pages) target_retypeset_page = total_pages;
            if (target_retypeset_page < 1) target_retypeset_page = 1;
            int dirty_start_page = (invalidate_from_page > 0)
                ? invalidate_from_page
                : texeditor_first_changed_page_in_range(rollback_page, target_retypeset_page);
            const texeditor_display_list_t *dl = texeditor_get_page_display_list(target_retypeset_page);
            printf("\n{\"event\":\"page_rendered\",\"page\":%d,\"pages\":%d,\"total_pages\":%d,\"rollback_page\":%d,\"dirty_start_page\":%d,\"invalidate_from_page\":%d,\"status\":%s,\"retypeset_ms\":%.2f,\"restore_us\":%.1f,\"extract_us\":%.1f,\"converged\":%s,\"ripple_next_page\":%d,\"is_ripple\":false,\"needs_reconcile\":%s,\"reconcile_reason\":\"%s\"",
                   target_retypeset_page, total_pages, total_pages, rollback_page, dirty_start_page, invalidate_from_page, (rc == 0 ? "\"ok\"" : "\"error\""), retypeset_ms, restore_us,
                   dl ? dl->extract_us : 0.0,
                   converged ? "true" : "false", ripple_next,
                   strcmp(reconcile_reason, "none") != 0 ? "true" : "false", reconcile_reason);
            if (texeditor_is_pdf_mode()) {
                printf(",\"pdf_mode\":\"%s\",\"pdf_rev\":%d,\"pdf_delta_bytes\":%zu",
                       pdf_mode, texeditor_pdf_get_rev(), delta_bytes);
                if (delta_b64) {
                    printf(",\"pdf_delta_b64\":\"%s\"", delta_b64);
                } else if (delta_path) {
                    printf(",\"pdf_delta_path\":\"%s\"", delta_path);
                }
            }
            printf(",\"display_list\":");
            if (dl) {
                texeditor_serialize_display_list_json_compact(stdout, dl);
            } else {
                printf("null");
            }
            if (rc == 0 && cursor_off >= 0 && vfs_idx >= 0) {
                int pl_page = 0;
                texeditor_display_glyph_t pl_g;
                memset(&pl_g, 0, sizeof(pl_g));
                int pl_rc = texeditor_find_glyph_by_offset_pref(
                    target_retypeset_page, (uint16_t)(vfs_idx + 1), (uint32_t)cursor_off,
                    target_retypeset_page, 0, 0, &pl_page, &pl_g);
                if (pl_rc == 0) {
                    printf(",\"preview_location\":");
                    texeditor_emit_preview_location_json(
                        stdout, pl_rc, pl_page > 0 ? pl_page : target_retypeset_page,
                        &pl_g, (uint16_t)(vfs_idx + 1), (uint32_t)cursor_off, 0);
                }
            }
            printf("}\n");
            fflush(stdout);
            free(delta_b64);
        } else if (strcmp(cmd, "ripple") == 0) {
            int page = 1;
            json_get_int(line_buf, "page", &page);
            if (page < 1) page = 1;

            double retypeset_ms = 0.0, restore_us = 0.0;
            int converged = 0;
            int invalidate_from_page = 0;
            texeditor_last_edit_aux_changed = 0;
            texeditor_pdf_reset_last_edit_flags();
            int rc = texeditor_worker_retypeset_range(page, page,
                                                      &retypeset_ms, &restore_us, &converged);
            int total_pages = texeditor_get_total_pages();
            const char *pdf_mode = "none";
            char *delta_b64 = NULL;
            const char *delta_path = NULL;
            size_t delta_bytes = 0;

            int base_total_pages = texeditor_pdf_get_base_total_pages();
            int sync_max_pages = texeditor_sync_rebuild_max_pages();
            int allow_sync_full_rebuild =
                (base_total_pages <= sync_max_pages &&
                 total_pages <= sync_max_pages);
            int allow_sync_aux_rebuild = allow_sync_full_rebuild && !texeditor_defer_aux_rebuild();
            int needs_aux_rebuild = (texeditor_last_edit_aux_changed ||
                (texeditor_is_pdf_mode() && texeditor_pdf_last_edit_needs_c0_rebuild()));
            int needs_page_count_rebuild =
                (texeditor_is_pdf_mode() && texeditor_pdf_last_edit_page_count_mismatch());
            const char *reconcile_reason = "none";
            if (rc == 0) {
                if (needs_aux_rebuild && !allow_sync_aux_rebuild) {
                    reconcile_reason = "aux_changed";
                } else if (needs_page_count_rebuild && !allow_sync_full_rebuild) {
                    reconcile_reason = "page_count";
                }
            }

            if (rc == 0 && texeditor_is_pdf_mode()) {
                if (allow_sync_aux_rebuild && needs_aux_rebuild &&
                    texeditor_has_c0_checkpoint()) {
                    int c0_passes = 0;
                    uint64_t tc0_start = texeditor_worker_now_ns();
                    int c0_rc = texeditor_worker_run_c0_fixed_point(&c0_passes, &restore_us);
                    retypeset_ms += (double)(texeditor_worker_now_ns() - tc0_start) / 1000000.0;
                    total_pages = texeditor_get_total_pages();
                    if (c0_rc == 0) {
                        pdf_mode = "base";
                        converged = 1;
                        invalidate_from_page = 1;
                    } else {
                        rc = -1;
                        converged = 1;
                    }
                } else if (allow_sync_full_rebuild && needs_page_count_rebuild) {
                    int min_dirty = page;
                    int lowest_active = texeditor_pdf_get_lowest_active_delta_page();
                    if (lowest_active > 0 && lowest_active < min_dirty) {
                        min_dirty = lowest_active;
                    }
                    int actual_start = min_dirty;
                    uint64_t ts_start = texeditor_worker_now_ns();
                    int seq_rc = texeditor_worker_run_sequential_pdf_rebuild(min_dirty, &actual_start, &restore_us);
                    retypeset_ms += (double)(texeditor_worker_now_ns() - ts_start) / 1000000.0;
                    total_pages = texeditor_get_total_pages();
                    if (seq_rc == 0) {
                        pdf_mode = "base";
                        converged = 1;
                        invalidate_from_page = actual_start;
                    } else {
                        rc = -1;
                        converged = 1;
                    }
                } else {
                    texeditor_pdf_finish_delta_and_emit_fonts(page);
                    if (texeditor_pdf_write_delta_payload_for_ipc(&delta_b64, &delta_path, &delta_bytes) > 0) {
                        pdf_mode = "delta";
                    }
                }
            } else if (rc == 0 && allow_sync_aux_rebuild &&
                       texeditor_last_edit_aux_changed && texeditor_has_c0_checkpoint()) {
                int c0_passes = 0;
                uint64_t tc0_start = texeditor_worker_now_ns();
                int c0_rc = texeditor_worker_run_c0_fixed_point(&c0_passes, &restore_us);
                retypeset_ms += (double)(texeditor_worker_now_ns() - tc0_start) / 1000000.0;
                total_pages = texeditor_get_total_pages();
                if (c0_rc == 0) {
                    converged = 1;
                    invalidate_from_page = 1;
                } else {
                    rc = -1;
                    converged = 1;
                }
            }
            if (rc != 0) {
                converged = 1;
            }
            int ripple_next = (!converged && page + 1 < TEXEDITOR_MAX_CHECKPOINTS) ? (page + 1) : 0;
            if (ripple_next > total_pages) total_pages = ripple_next;
            if (page > total_pages) page = total_pages;
            if (page < 1) page = 1;
            int dirty_start_page = (invalidate_from_page > 0)
                ? invalidate_from_page
                : texeditor_first_changed_page_in_range(page, page);
            const texeditor_display_list_t *dl = texeditor_get_page_display_list(page);
            printf("\n{\"event\":\"page_rendered\",\"page\":%d,\"pages\":%d,\"total_pages\":%d,\"rollback_page\":%d,\"dirty_start_page\":%d,\"invalidate_from_page\":%d,\"status\":%s,\"retypeset_ms\":%.2f,\"restore_us\":%.1f,\"extract_us\":%.1f,\"converged\":%s,\"ripple_next_page\":%d,\"is_ripple\":true,\"needs_reconcile\":%s,\"reconcile_reason\":\"%s\"",
                   page, total_pages, total_pages, page, dirty_start_page, invalidate_from_page, (rc == 0 ? "\"ok\"" : "\"error\""), retypeset_ms, restore_us,
                   dl ? dl->extract_us : 0.0,
                   converged ? "true" : "false", ripple_next,
                   strcmp(reconcile_reason, "none") != 0 ? "true" : "false", reconcile_reason);
            if (texeditor_is_pdf_mode()) {
                printf(",\"pdf_mode\":\"%s\",\"pdf_rev\":%d,\"pdf_delta_bytes\":%zu",
                       pdf_mode, texeditor_pdf_get_rev(), delta_bytes);
                if (delta_b64) {
                    printf(",\"pdf_delta_b64\":\"%s\"", delta_b64);
                } else if (delta_path) {
                    printf(",\"pdf_delta_path\":\"%s\"", delta_path);
                }
            }
            printf(",\"display_list\":");
            if (dl) {
                texeditor_serialize_display_list_json_compact(stdout, dl);
            } else {
                printf("null");
            }
            printf("}\n");
            fflush(stdout);
            free(delta_b64);
        } else if (strcmp(cmd, "sync_to_source") == 0) {
            int page = 1;
            int32_t x_sp = 0, y_sp = 0;
            json_get_int(line_buf, "page", &page);
            json_get_int32(line_buf, "x_sp", &x_sp);
            json_get_int32(line_buf, "y_sp", &y_sp);

            texeditor_ensure_page_display_list(page);
            texeditor_hit_result_t hit;
            int rc = texeditor_hit_test_resolved(page, x_sp, y_sp, &hit);

            const char *file_name_hit = "";
            if (rc == 0 && hit.file_id > 0 && hit.file_id <= (uint16_t)texeditor_vfs_file_count &&
                texeditor_vfs_files[hit.file_id - 1].in_use) {
                file_name_hit = texeditor_basename(texeditor_vfs_files[hit.file_id - 1].name);
            }

            printf("\n{\"event\":\"source_location\",\"page\":%d,\"status\":%s,\"file_id\":%u,\"file\":\"%s\","
                   "\"char_offset\":%u,\"macro_offset\":%u,\"cursor_offset\":%u,\"token_end\":%u,\"caret_side\":\"%s\","
                   "\"item_x_sp\":%d,\"item_y_sp\":%d,\"item_width_sp\":%d,\"item_height_sp\":%d,\"item_depth_sp\":%d,"
                   "\"role\":%u,\"group_id\":%u}\n",
                   page, (rc == 0 ? "\"ok\"" : "\"not_found\""), (unsigned)hit.file_id, file_name_hit,
                   (unsigned)hit.char_offset, (unsigned)hit.macro_offset,
                   (unsigned)hit.cursor_offset, (unsigned)hit.token_end,
                   (hit.is_after ? "after" : "before"),
                   (int)hit.x_sp, (int)hit.y_sp, (int)hit.width_sp, (int)hit.height_sp, (int)hit.depth_sp,
                   (unsigned)hit.role, (unsigned)hit.group_id);
            fflush(stdout);
        } else if (strcmp(cmd, "sync_to_preview") == 0) {
            int page = 0;
            int char_off = 0;
            int prefer_page = 0;
            int prefer_x_sp = 0;
            int prefer_y_sp = 0;
            json_get_int(line_buf, "page", &page);
            json_get_int(line_buf, "char_offset", &char_off);
            json_get_int(line_buf, "prefer_page", &prefer_page);
            json_get_int(line_buf, "prefer_x_sp", &prefer_x_sp);
            json_get_int(line_buf, "prefer_y_sp", &prefer_y_sp);

            int fid = 0;
            json_get_int(line_buf, "file_id", &fid);
            if (fid <= 0) {
                char fname[512];
                fname[0] = '\0';
                if (json_get_string(line_buf, "file", fname, sizeof(fname)) == 0 && fname[0] != '\0') {
                    int vidx = texeditor_vfs_find_file(fname);
                    if (vidx >= 0) fid = vidx + 1;
                }
            }

            if (page > 0) {
                texeditor_ensure_page_display_list(page);
            }
            if (char_off > 0) {
                int cands[3];
                int ncands = texeditor_dl_find_candidate_pages((uint16_t)fid, (uint32_t)char_off, cands, 3);
                if (ncands > 0 && texeditor_get_page_display_list(cands[0]) == NULL) {
                    texeditor_ensure_page_display_list(cands[0]);
                }
            }

            int out_p = 0;
            texeditor_display_glyph_t g;
            memset(&g, 0, sizeof(g));
            int rc = texeditor_find_glyph_by_offset_pref(page, (uint16_t)fid, (uint32_t)char_off,
                                                         prefer_page, (int32_t)prefer_x_sp,
                                                         (int32_t)prefer_y_sp, &out_p, &g);

            texeditor_emit_preview_location_json(
                stdout, rc, out_p > 0 ? out_p : page, &g, (uint16_t)fid, (uint32_t)char_off, 1);
            printf("\n");
            fflush(stdout);
        } else if (strcmp(cmd, "warm_checkpoint") == 0) {
            int page = 1;
            json_get_int(line_buf, "page", &page);
            if (page < 1) page = 1;
            int max_p = texeditor_get_total_pages();
            if (max_p > 0 && page > max_p) page = max_p;
            if (page >= TEXEDITOR_MAX_CHECKPOINTS) page = TEXEDITOR_MAX_CHECKPOINTS - 1;

            int prev_cp = (page > 1) ? (page - 1) : 1;
            int already_warm = (texeditor_checkpoint_is_valid(page) && texeditor_checkpoint_is_valid(prev_cp));
            int rc = 0;
            double restore_us = 0.0;
            uint64_t t_w0 = texeditor_worker_now_ns();
            if (!already_warm) {
                if (!texeditor_checkpoint_is_valid(page)) {
                    rc = texeditor_worker_fast_forward_to(page, &restore_us);
                }
                if (rc == 0 && prev_cp > 1 && !texeditor_checkpoint_is_valid(prev_cp)) {
                    rc = texeditor_worker_fast_forward_to(prev_cp, &restore_us);
                }
            }
            double warm_ms = (double)(texeditor_worker_now_ns() - t_w0) / 1000000.0;
            printf("\n{\"event\":\"checkpoint_warmed\",\"page\":%d,\"status\":%s,\"warm_ms\":%.2f,\"restore_us\":%.1f,\"already_warm\":%s}\n",
                   page, (rc == 0 ? "\"ok\"" : "\"error\""), warm_ms, restore_us,
                   already_warm ? "true" : "false");
            fflush(stdout);
        } else if (strcmp(cmd, "reconcile_c0") == 0) {
            int target_page = 1;
            json_get_int(line_buf, "target_page", &target_page);
            if (target_page < 1) target_page = 1;

            int c0_passes = 0;
            double restore_us = 0.0;
            uint64_t t_rec0 = texeditor_worker_now_ns();
            int rc = texeditor_has_c0_checkpoint()
                ? texeditor_worker_run_c0_fixed_point(&c0_passes, &restore_us)
                : -1;
            double reconcile_ms = (double)(texeditor_worker_now_ns() - t_rec0) / 1000000.0;

            int total_pages = texeditor_get_total_pages();
            if (total_pages < 1) total_pages = 1;
            if (target_page > total_pages) target_page = total_pages;

            const texeditor_display_list_t *dl = (rc == 0) ? texeditor_get_page_display_list(target_page) : NULL;
            printf("\n{\"event\":\"reconcile_done\",\"status\":%s,\"page\":%d,\"pages\":%d,\"total_pages\":%d,\"passes\":%d,\"reconcile_ms\":%.2f,\"restore_us\":%.1f,\"invalidate_from_page\":1,\"display_list\":",
                   (rc == 0 ? "\"ok\"" : "\"error\""),
                   target_page, total_pages, total_pages, c0_passes, reconcile_ms, restore_us);
            if (dl) {
                texeditor_serialize_display_list_json_compact(stdout, dl);
            } else {
                printf("null");
            }
            printf("}\n");
            fflush(stdout);
    } else if (strcmp(cmd, "exit") == 0) {
        printf("\n{\"event\":\"bye\",\"status\":\"ok\"}\n");
        fflush(stdout);
        return 1;
    } else {
        printf("\n{\"event\":\"error\",\"message\":\"unknown command: %s\"}\n", cmd);
        fflush(stdout);
    }
    return 0;
}

#if TEXEDITOR_OS_WASM
EMSCRIPTEN_KEEPALIVE
int texeditor_wasm_dispatch(const char *json_line)
{
    return texeditor_worker_dispatch_line(json_line);
}
#endif

/*
 * Main Persistent Worker IPC loop: reads JSON-RPC on stdin, emits JSON on stdout.
 * In WebAssembly mode, announces readiness and parks with live runtime for JS dispatch.
 */
void texeditor_worker_ipc_loop(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
#if !TEXEDITOR_OS_WASM
    setvbuf(stdin, NULL, _IOLBF, 0);
#endif

    texeditor_arena_ensure_active_keyframe();
    int total_pages = texeditor_get_total_pages();
    if (total_pages < (int)totalpages) total_pages = (int)totalpages;
    if (total_pages < 1) total_pages = 1;
    printf("\n{\"event\":\"ready\",\"pages\":%d,\"total_pages\":%d,\"status\":\"ok\"}\n", total_pages, total_pages);
    fflush(stdout);

#if TEXEDITOR_OS_WASM
    emscripten_exit_with_live_runtime();
#else
    char *line_buf = (char *)malloc(TEXEDITOR_IPC_MAX_LINE);
    if (!line_buf) return;

    while (fgets(line_buf, TEXEDITOR_IPC_MAX_LINE, stdin) != NULL) {
        size_t len = strlen(line_buf);
        while (len > 0 && (line_buf[len - 1] == '\n' || line_buf[len - 1] == '\r')) {
            line_buf[--len] = '\0';
        }
        if (len == 0) continue;
        if (texeditor_worker_dispatch_line(line_buf) != 0) {
            break;
        }
    }

    free(line_buf);
    /* Wait loop ended (stdin EOF / exit); exit cleanly rather than returning to broken final_cleanup */
    exit(0);
#endif
}
