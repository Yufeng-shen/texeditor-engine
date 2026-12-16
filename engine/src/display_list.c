/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 Yufeng Shen */
/*
 * display_list.c — Direct Display-List Extractor, Page Cache & JSON/Binary Serializer.
 *
 * Extracts glyphs, rules, math highlights, and specials from TeX's shipped-out
 * box[255] node list (applying glue ratios, microtype expansion, matrix/color stacks),
 * manages the 256-page display-list cache, and serializes JSON/binary IPC payloads.
 *
 * Related modules (included via texeditor_engine.c):
 *  - src_tag_tracker.c: parallel mem_src_tag[] / mem_role_group[] shadow tracking
 *  - sync_solver.c:     forward & inverse cursor synchronization solver
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <math.h>

#include "display_list.h"
#include "vfs_aux.h"
#include "profiler.h"
#include "web2c_bridge.h"

#define TEXEDITOR_COLOR_STACK_CAP 128

extern int texeditor_should_skip_pdf_shipout(void);

static texeditor_display_list_t texeditor_current_dl;
static int texeditor_dl_initialized = 0;
static int texeditor_dl_report_enabled = -1;

/* Per-page stats for the Milestone 4 report */
typedef struct {
    int page_num;
    size_t glyph_count;
    size_t rule_count;
    size_t special_count;
    double extract_us;
} texeditor_dl_page_stat_t;

#define TEXEDITOR_MAX_DL_PAGES 10240
static texeditor_dl_page_stat_t texeditor_dl_page_stats[TEXEDITOR_MAX_DL_PAGES];
static int texeditor_dl_page_stat_count = 0;

static texeditor_display_list_t texeditor_page_cache[TEXEDITOR_MAX_CACHED_PAGES];
static int texeditor_page_cache_valid[TEXEDITOR_MAX_CACHED_PAGES];

typedef struct {
    uint16_t file_id;
    uint32_t min_offset;
    uint32_t max_offset;
} texeditor_page_file_span_t;

typedef struct {
    uint8_t valid;
    uint8_t span_count;
    uint32_t applied_edit_seq;
    texeditor_page_file_span_t spans[TEXEDITOR_PAGE_SUMMARY_MAX_FILES];
} texeditor_page_summary_t;

static texeditor_page_summary_t texeditor_page_summary[TEXEDITOR_MAX_CACHED_PAGES];
static uint64_t texeditor_page_lru_tick[TEXEDITOR_MAX_CACHED_PAGES];
static uint64_t texeditor_page_lru_clock = 0;
static int texeditor_page_cache_loaded_count = 0;
static int texeditor_dl_lru_max_pages = -1;

static int texeditor_dl_resolve_lru_cap(void)
{
    if (texeditor_dl_lru_max_pages < 0) {
        int cap = TEXEDITOR_DL_LRU_DEFAULT_PAGES;
        const char *env = getenv("TEXEDITOR_DL_LRU_MAX_PAGES");
        if (env && *env) {
            int parsed = atoi(env);
            if (parsed >= 2 && parsed <= TEXEDITOR_MAX_CACHED_PAGES) {
                cap = parsed;
            }
        }
        texeditor_dl_lru_max_pages = cap;
    }
    return texeditor_dl_lru_max_pages;
}

void texeditor_dl_set_lru_cap(int max_pages)
{
    if (max_pages >= 2 && max_pages <= TEXEDITOR_MAX_CACHED_PAGES) {
        texeditor_dl_lru_max_pages = max_pages;
    }
}

int texeditor_dl_get_loaded_cache_count(void)
{
    return texeditor_page_cache_loaded_count;
}

int texeditor_dl_has_page_summary(int page_num)
{
    if (page_num < 1 || page_num >= TEXEDITOR_MAX_CACHED_PAGES) return 0;
    return texeditor_page_summary[page_num].valid != 0;
}

static void texeditor_dl_free_slot_buffers(texeditor_display_list_t *dl)
{
    if (!dl) return;
    free(dl->glyphs);
    free(dl->rules);
    free(dl->specials);
    free(dl->cells);
    memset(dl, 0, sizeof(*dl));
}

static void texeditor_dl_summary_record_offset(texeditor_page_summary_t *sum, uint16_t fid, uint32_t off)
{
    if (!sum || fid == 0 || off == 0) return;
    for (uint8_t i = 0; i < sum->span_count; i++) {
        if (sum->spans[i].file_id == fid) {
            if (off < sum->spans[i].min_offset) sum->spans[i].min_offset = off;
            if (off > sum->spans[i].max_offset) sum->spans[i].max_offset = off;
            return;
        }
    }
    if (sum->span_count < TEXEDITOR_PAGE_SUMMARY_MAX_FILES) {
        sum->spans[sum->span_count].file_id = fid;
        sum->spans[sum->span_count].min_offset = off;
        sum->spans[sum->span_count].max_offset = off;
        sum->span_count++;
    }
}

static void texeditor_dl_update_summary_from_dl(int page_num, const texeditor_display_list_t *dl)
{
    if (page_num < 1 || page_num >= TEXEDITOR_MAX_CACHED_PAGES || !dl) return;
    texeditor_page_summary_t *sum = &texeditor_page_summary[page_num];
    memset(sum, 0, sizeof(*sum));
    sum->valid = 1;
    sum->applied_edit_seq = dl->applied_edit_seq;

    for (size_t i = 0; i < dl->glyph_count; i++) {
        uint64_t tag = dl->glyphs[i].src_tag;
        if (tag == 0) continue;
        uint16_t fid = TEXEDITOR_TAG_FILE_ID(tag);
        uint32_t coff = TEXEDITOR_TAG_CHAR_OFF(tag);
        uint32_t moff = TEXEDITOR_TAG_MACRO_OFF(tag);
        texeditor_dl_summary_record_offset(sum, fid, coff > 0 ? coff : moff);
    }
    for (size_t i = 0; i < dl->rule_count; i++) {
        uint64_t tag = dl->rules[i].src_tag;
        if (tag == 0) continue;
        uint16_t fid = TEXEDITOR_TAG_FILE_ID(tag);
        uint32_t coff = TEXEDITOR_TAG_CHAR_OFF(tag);
        uint32_t moff = TEXEDITOR_TAG_MACRO_OFF(tag);
        texeditor_dl_summary_record_offset(sum, fid, coff > 0 ? coff : moff);
    }
    for (size_t i = 0; i < dl->cell_count; i++) {
        const texeditor_align_cell_t *c = &dl->cells[i];
        if (c->file_id == 0) continue;
        texeditor_dl_summary_record_offset(sum, c->file_id, c->cmd_offset);
    }
}

static void texeditor_dl_evict_if_needed(int keep_page)
{
    int cap = texeditor_dl_resolve_lru_cap();
    if (cap >= TEXEDITOR_MAX_CACHED_PAGES || texeditor_page_cache_loaded_count <= cap) {
        return;
    }
    while (texeditor_page_cache_loaded_count > cap) {
        int victim = -1;
        uint64_t oldest_tick = UINT64_MAX;
        for (int p = 1; p < TEXEDITOR_MAX_CACHED_PAGES; p++) {
            if (p == keep_page || !texeditor_page_cache_valid[p]) continue;
            if (texeditor_page_lru_tick[p] < oldest_tick) {
                oldest_tick = texeditor_page_lru_tick[p];
                victim = p;
            }
        }
        if (victim < 0) break;
        texeditor_dl_free_slot_buffers(&texeditor_page_cache[victim]);
        texeditor_page_cache_valid[victim] = 0;
        texeditor_page_lru_tick[victim] = 0;
        if (texeditor_page_cache_loaded_count > 0) {
            texeditor_page_cache_loaded_count--;
        }
    }
}

typedef struct {
    uint16_t file_id;
    size_t edit_offset;
    size_t delete_len;
    size_t insert_len;
} texeditor_dl_edit_record_t;

static texeditor_dl_edit_record_t *texeditor_dl_edit_log = NULL;
static size_t texeditor_dl_edit_log_len = 0;
static size_t texeditor_dl_edit_log_cap = 0;

static void texeditor_dl_copy(texeditor_display_list_t *dst, const texeditor_display_list_t *src)
{
    dst->page_num = src->page_num;
    dst->page_width_sp = src->page_width_sp;
    dst->page_height_sp = src->page_height_sp;
    dst->extract_us = src->extract_us;
    dst->applied_edit_seq = src->applied_edit_seq;

    if (src->glyph_count > dst->glyph_cap) {
        dst->glyph_cap = src->glyph_count + 64;
        dst->glyphs = (texeditor_display_glyph_t *)realloc(dst->glyphs, dst->glyph_cap * sizeof(texeditor_display_glyph_t));
    }
    dst->glyph_count = src->glyph_count;
    if (src->glyph_count > 0 && dst->glyphs) {
        memcpy(dst->glyphs, src->glyphs, src->glyph_count * sizeof(texeditor_display_glyph_t));
    }

    if (src->rule_count > dst->rule_cap) {
        dst->rule_cap = src->rule_count + 16;
        dst->rules = (texeditor_display_rule_t *)realloc(dst->rules, dst->rule_cap * sizeof(texeditor_display_rule_t));
    }
    dst->rule_count = src->rule_count;
    if (src->rule_count > 0 && dst->rules) {
        memcpy(dst->rules, src->rules, src->rule_count * sizeof(texeditor_display_rule_t));
    }

    if (src->special_count > dst->special_cap) {
        dst->special_cap = src->special_count + 16;
        dst->specials = (texeditor_display_special_t *)realloc(dst->specials, dst->special_cap * sizeof(texeditor_display_special_t));
    }
    dst->special_count = src->special_count;
    if (src->special_count > 0 && dst->specials) {
        memcpy(dst->specials, src->specials, src->special_count * sizeof(texeditor_display_special_t));
    }

    if (src->cell_count > dst->cell_cap) {
        dst->cell_cap = src->cell_count + 32;
        dst->cells = (texeditor_align_cell_t *)realloc(dst->cells, dst->cell_cap * sizeof(texeditor_align_cell_t));
    }
    dst->cell_count = src->cell_count;
    if (src->cell_count > 0 && dst->cells) {
        memcpy(dst->cells, src->cells, src->cell_count * sizeof(texeditor_align_cell_t));
    }
}

static uint64_t texeditor_dl_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int texeditor_is_dl_enabled(void)
{
    if (texeditor_dl_report_enabled < 0) {
        const char *e1 = getenv("TEXEDITOR_DISPLAY_LIST");
        const char *e2 = getenv("TEXEDITOR_DL_DUMP");
        const char *e3 = getenv("TEXEDITOR_DL_BIN_DUMP");
        const char *e4 = getenv("TEXEDITOR_WORKER");
        texeditor_dl_report_enabled = ((e1 && *e1 && *e1 != '0') ||
                                       (e2 && *e2) ||
                                       (e3 && *e3) ||
                                       (e4 && *e4 && *e4 != '0')) ? 1 : 0;
    }
    return texeditor_dl_report_enabled;
}

void texeditor_dl_init(void)
{
    if (iniversion || texeditor_dl_initialized) return;
    texeditor_dl_initialized = 1;
    memset(&texeditor_current_dl, 0, sizeof(texeditor_current_dl));
    texeditor_src_tag_reset_all();
}

/*
 * Color parser helper: parses strings from \pdfcolorstack like "1 0 0 rg 1 0 0 RG"
 */
static uint32_t texeditor_parse_color(const char *str)
{
    if (str == NULL || *str == '\0') {
        return 0x000000FF; /* Default: Black */
    }
    while (*str == ' ' || *str == '\t' || *str == '\n' || *str == '\r') {
        str++;
    }
    float c1 = 0.0f, c2 = 0.0f, c3 = 0.0f, c4 = 0.0f;
    char op[8] = {0};
    /* Try CMYK: 4 floats + op */
    if (sscanf(str, "%f %f %f %f %7s", &c1, &c2, &c3, &c4, op) >= 4) {
        if (op[0] == 'k' || op[0] == 'K' || c4 > 0.0f) {
            float r = (1.0f - c1) * (1.0f - c4);
            float g = (1.0f - c2) * (1.0f - c4);
            float b = (1.0f - c3) * (1.0f - c4);
            if (r < 0.0f) r = 0.0f; else if (r > 1.0f) r = 1.0f;
            if (g < 0.0f) g = 0.0f; else if (g > 1.0f) g = 1.0f;
            if (b < 0.0f) b = 0.0f; else if (b > 1.0f) b = 1.0f;
            uint8_t ur = (uint8_t)roundf(r * 255.0f);
            uint8_t ug = (uint8_t)roundf(g * 255.0f);
            uint8_t ub = (uint8_t)roundf(b * 255.0f);
            return ((uint32_t)ur << 24) | ((uint32_t)ug << 16) | ((uint32_t)ub << 8) | 0xFF;
        }
    }
    /* Try RGB: 3 floats + op */
    if (sscanf(str, "%f %f %f %7s", &c1, &c2, &c3, op) >= 3) {
        if (c1 < 0.0f) c1 = 0.0f; else if (c1 > 1.0f) c1 = 1.0f;
        if (c2 < 0.0f) c2 = 0.0f; else if (c2 > 1.0f) c2 = 1.0f;
        if (c3 < 0.0f) c3 = 0.0f; else if (c3 > 1.0f) c3 = 1.0f;
        uint8_t ur = (uint8_t)roundf(c1 * 255.0f);
        uint8_t ug = (uint8_t)roundf(c2 * 255.0f);
        uint8_t ub = (uint8_t)roundf(c3 * 255.0f);
        return ((uint32_t)ur << 24) | ((uint32_t)ug << 16) | ((uint32_t)ub << 8) | 0xFF;
    }
    /* Try Gray: 1 float + op */
    if (sscanf(str, "%f %7s", &c1, op) >= 1) {
        if (c1 < 0.0f) c1 = 0.0f; else if (c1 > 1.0f) c1 = 1.0f;
        uint8_t ug = (uint8_t)roundf(c1 * 255.0f);
        return ((uint32_t)ug << 24) | ((uint32_t)ug << 16) | ((uint32_t)ug << 8) | 0xFF;
    }
    return 0x000000FF;
}

static void texeditor_dl_add_glyph(texeditor_display_list_t *dl,
                                   int32_t x_sp, int32_t y_sp,
                                   int32_t w_sp, int32_t h_sp, int32_t d_sp,
                                   uint16_t font_id, uint16_t char_code,
                                   uint32_t color_rgba, uint64_t src_tag,
                                   uint8_t role, uint32_t group_id)
{
    if (dl->glyph_count >= dl->glyph_cap) {
        size_t new_cap = dl->glyph_cap == 0 ? 8192 : dl->glyph_cap * 2;
        dl->glyphs = (texeditor_display_glyph_t *)realloc(dl->glyphs, new_cap * sizeof(texeditor_display_glyph_t));
        dl->glyph_cap = new_cap;
    }
    texeditor_display_glyph_t *g = &dl->glyphs[dl->glyph_count++];
    memset(g, 0, sizeof(*g));
    g->x_sp = x_sp;
    g->y_sp = y_sp;
    g->width_sp = w_sp;
    g->height_sp = h_sp;
    g->depth_sp = d_sp;
    g->font_id = font_id;
    g->char_code = char_code;
    g->color_rgba = color_rgba;
    g->src_tag = src_tag;
    g->role = role;
    g->group_id = group_id;
}

static void texeditor_dl_add_rule(texeditor_display_list_t *dl,
                                  int32_t x_sp, int32_t y_sp,
                                  int32_t w_sp, int32_t h_sp,
                                  uint32_t color_rgba, uint64_t src_tag,
                                  uint8_t role, uint32_t group_id)
{
    if (dl->rule_count >= dl->rule_cap) {
        size_t new_cap = dl->rule_cap == 0 ? 512 : dl->rule_cap * 2;
        dl->rules = (texeditor_display_rule_t *)realloc(dl->rules, new_cap * sizeof(texeditor_display_rule_t));
        dl->rule_cap = new_cap;
    }
    texeditor_display_rule_t *r = &dl->rules[dl->rule_count++];
    memset(r, 0, sizeof(*r));
    r->x_sp = x_sp;
    r->y_sp = y_sp;
    r->width_sp = w_sp;
    r->height_sp = h_sp;
    r->color_rgba = color_rgba;
    r->src_tag = src_tag;
    r->role = role;
    r->group_id = group_id;
}

static void texeditor_dl_add_special(texeditor_display_list_t *dl,
                                     int32_t x_sp, int32_t y_sp,
                                     int32_t w_sp, int32_t h_sp,
                                     uint32_t special_type, uint64_t src_tag)
{
    if (dl->special_count >= dl->special_cap) {
        size_t new_cap = dl->special_cap == 0 ? 256 : dl->special_cap * 2;
        dl->specials = (texeditor_display_special_t *)realloc(dl->specials, new_cap * sizeof(texeditor_display_special_t));
        dl->special_cap = new_cap;
    }
    texeditor_display_special_t *s = &dl->specials[dl->special_count++];
    s->x_sp = x_sp;
    s->y_sp = y_sp;
    s->width_sp = w_sp;
    s->height_sp = h_sp;
    s->special_type = special_type;
    s->src_tag = src_tag;
}

/* 2D Affine Transform Matrix Stack for pdf_setmatrix_node / pdf_save_node / pdf_restore_node */
#define TEXEDITOR_MATRIX_STACK_CAP 64
typedef struct {
    double a, b, c, d, e, f;
} texeditor_matrix_t;

static texeditor_matrix_t texeditor_cur_matrix = { 1.0, 0.0, 0.0, 1.0, 0.0, 0.0 };
static texeditor_matrix_t texeditor_matrix_stack[TEXEDITOR_MATRIX_STACK_CAP];
static int texeditor_matrix_stack_ptr = 0;

/* Forward declarations for recursive box traversal */
static void texeditor_extract_hlist(halfword this_box, int32_t cur_h, int32_t cur_v,
                                    texeditor_display_list_t *dl,
                                    uint32_t *active_color, uint32_t *color_stack, int *cstack_ptr,
                                    int32_t page_h);
static void texeditor_extract_vlist(halfword this_box, int32_t cur_h, int32_t cur_v,
                                    texeditor_display_list_t *dl,
                                    uint32_t *active_color, uint32_t *color_stack, int *cstack_ptr,
                                    int32_t page_h);

/*
 * Handle whatsit node side effects and display specials
 */
static void texeditor_extract_whatsit(halfword p, int32_t cur_h, int32_t cur_v,
                                      halfword this_box, texeditor_display_list_t *dl,
                                      uint32_t *active_color, uint32_t *color_stack, int *cstack_ptr,
                                      int32_t page_h)
{
    (void)this_box;
    quarterword s = zmem[p].hh.b1;
    uint64_t tag = (texeditor_mem_src_tag != NULL && p >= memmin && p <= memmax) ? texeditor_mem_src_tag[p] : 0;

    /* 1. Delayed \openout (0), \write (1), \closeout (2) */
    if (s <= 2) {
        /* When pdf_ship_out is bypassed in live preview mode, execute outwhat(p)
         * directly so .aux/.toc/.out streams receive all delayed writes! */
        if (texeditor_should_skip_pdf_shipout()) {
            zoutwhat(p);
        }
    }
    /* 2. pdf_save_pos_node (subtype 23 = 7 + 16) */
    else if (s == TEXEDITOR_WHATSIT_PDF_SAVE_POS) {
        pdflastxpos = cur_h;
        pdflastypos = page_h - cur_v;
    }
    /* 3. pdf_colorstack_node (subtype 40 = 7 + 33) */
    else if (s == TEXEDITOR_WHATSIT_PDF_COLORSTACK) {
        quarterword cmd = zmem[p + 1].hh.v.LH;
        char color_buf[256];
        size_t len = 0;
        color_buf[0] = '\0';

        if (cmd <= 1) { /* colorstack_set (0) or colorstack_push (1) */
            halfword data = zmem[p + 2].hh.v.RH;
            if (data != TEXEDITOR_NULL && data >= himemmin && data <= memmax) {
                halfword tok = zmem[data].hh.v.RH;
                while (tok != TEXEDITOR_NULL && tok >= himemmin && tok <= memmax && len + 1 < sizeof(color_buf)) {
                    halfword t = zmem[tok].hh.v.LH;
                    if (t < 4096) {
                        color_buf[len++] = (char)(t & 0xFF);
                    }
                    tok = zmem[tok].hh.v.RH;
                }
            }
            color_buf[len] = '\0';
            uint32_t c = texeditor_parse_color(color_buf);
            if (cmd == 1) { /* push */
                if (*cstack_ptr < TEXEDITOR_COLOR_STACK_CAP) {
                    color_stack[(*cstack_ptr)++] = *active_color;
                }
            }
            *active_color = c;
        } else if (cmd == 2) { /* colorstack_pop (2) */
            if (*cstack_ptr > 0) {
                *active_color = color_stack[--(*cstack_ptr)];
            } else {
                *active_color = 0x000000FF;
            }
        }
    }
    /* 4. Graphics transform: pdf_setmatrix_node (41), pdf_save_node (42), pdf_restore_node (43) */
    else if (s == TEXEDITOR_WHATSIT_PDF_SETMATRIX) {
        /* Parse 4-component 2D matrix "a b c d" from token list at zmem[p + 1].hh.v.RH */
        char mat_buf[128];
        size_t len = 0;
        halfword data = zmem[p + 1].hh.v.RH;
        if (data != TEXEDITOR_NULL && data >= himemmin && data <= memmax) {
            halfword tok = zmem[data].hh.v.RH;
            while (tok != TEXEDITOR_NULL && tok >= himemmin && tok <= memmax && len + 1 < sizeof(mat_buf)) {
                halfword t = zmem[tok].hh.v.LH;
                if (t < 4096) {
                    mat_buf[len++] = (char)(t & 0xFF);
                }
                tok = zmem[tok].hh.v.RH;
            }
        }
        mat_buf[len] = '\0';
        double a = 1.0, b = 0.0, c = 0.0, d = 1.0;
        if (sscanf(mat_buf, "%lf %lf %lf %lf", &a, &b, &c, &d) == 4) {
            texeditor_matrix_t cur = texeditor_cur_matrix;
            texeditor_cur_matrix.a = cur.a * a + cur.c * b;
            texeditor_cur_matrix.b = cur.b * a + cur.d * b;
            texeditor_cur_matrix.c = cur.a * c + cur.c * d;
            texeditor_cur_matrix.d = cur.b * c + cur.d * d;
        }
        texeditor_dl_add_special(dl, cur_h, cur_v, 0, 0, (uint32_t)s, tag);
    }
    else if (s == TEXEDITOR_WHATSIT_PDF_SAVE) {
        if (texeditor_matrix_stack_ptr < TEXEDITOR_MATRIX_STACK_CAP) {
            texeditor_matrix_stack[texeditor_matrix_stack_ptr++] = texeditor_cur_matrix;
        }
        texeditor_dl_add_special(dl, cur_h, cur_v, 0, 0, (uint32_t)s, tag);
    }
    else if (s == TEXEDITOR_WHATSIT_PDF_RESTORE) {
        if (texeditor_matrix_stack_ptr > 0) {
            texeditor_cur_matrix = texeditor_matrix_stack[--texeditor_matrix_stack_ptr];
        }
        texeditor_dl_add_special(dl, cur_h, cur_v, 0, 0, (uint32_t)s, tag);
    }
    /* 5. XForm (12) or XImage (14) with CTM-transformed bounding box dimensions */
    else if (s == TEXEDITOR_WHATSIT_PDF_REFXFORM || s == TEXEDITOR_WHATSIT_PDF_REFXIMAGE) {
        double w_val = (double)zmem[p + 1].cint;
        double h_val = (double)zmem[p + 2].cint;
        double d_val = (double)zmem[p + 3].cint;
        double lx[4] = { 0.0, w_val, 0.0, w_val };
        double ly[4] = { -d_val, -d_val, h_val, h_val };
        double min_x = 1e18, max_x = -1e18;
        double min_y = 1e18, max_y = -1e18;
        for (int ci = 0; ci < 4; ci++) {
            double tx = (double)cur_h + texeditor_cur_matrix.a * lx[ci] + texeditor_cur_matrix.c * ly[ci];
            double ty = (double)cur_v - (texeditor_cur_matrix.b * lx[ci] + texeditor_cur_matrix.d * ly[ci]);
            if (tx < min_x) min_x = tx;
            if (tx > max_x) max_x = tx;
            if (ty < min_y) min_y = ty;
            if (ty > max_y) max_y = ty;
        }
        int32_t out_x = (int32_t)(min_x >= 0.0 ? (min_x + 0.5) : (min_x - 0.5));
        int32_t out_y = (int32_t)(max_y >= 0.0 ? (max_y + 0.5) : (max_y - 0.5));
        int32_t out_w = (int32_t)((max_x - min_x) >= 0.0 ? ((max_x - min_x) + 0.5) : ((max_x - min_x) - 0.5));
        int32_t out_h = (int32_t)((max_y - min_y) >= 0.0 ? ((max_y - min_y) + 0.5) : ((max_y - min_y) - 0.5));
        texeditor_dl_add_special(dl, out_x, out_y, out_w, out_h, (uint32_t)s, tag);
    }
    /* 6. PDF literal or special (3, 4, 7, 8) */
    else if (s == TEXEDITOR_WHATSIT_SPECIAL || s == TEXEDITOR_WHATSIT_LANGUAGE || s == TEXEDITOR_WHATSIT_PDF_LITERAL || s == TEXEDITOR_WHATSIT_PDF_LATELITERAL) {
        texeditor_dl_add_special(dl, cur_h, cur_v, 0, 0, (uint32_t)s, tag);
    }
}

static void texeditor_dl_add_cell(texeditor_display_list_t *dl,
                                  uint32_t group_id, uint32_t align_id,
                                  uint16_t file_id, uint32_t cmd_off,
                                  int32_t x_sp, int32_t y_sp,
                                  int32_t width_sp, int32_t height_sp, int32_t depth_sp)
{
    if (dl->cell_count >= dl->cell_cap) {
        size_t new_cap = dl->cell_cap == 0 ? 32 : dl->cell_cap * 2;
        texeditor_align_cell_t *next = (texeditor_align_cell_t *)realloc(
            dl->cells, new_cap * sizeof(texeditor_align_cell_t));
        if (!next) return;
        dl->cells = next;
        dl->cell_cap = new_cap;
    }
    texeditor_align_cell_t *c = &dl->cells[dl->cell_count++];
    c->group_id = group_id;
    c->align_id = align_id;
    c->file_id = file_id;
    c->cmd_offset = cmd_off;
    c->x_sp = x_sp;
    c->y_sp = y_sp;
    c->width_sp = width_sp;
    c->height_sp = height_sp;
    c->depth_sp = depth_sp;
}

static void texeditor_dl_maybe_emit_align_cell(texeditor_display_list_t *dl, halfword p,
                                               halfword parent_box, int32_t x_sp, int32_t y_sp)
{
    if (texeditor_mem_role_group == NULL || p < memmin || p > memmax) return;
    uint64_t rg = texeditor_mem_role_group[p];
    if (TEXEDITOR_RG_ROLE(rg) != TEXEDITOR_ROLE_CELL) return;

    uint64_t ctag = (texeditor_mem_src_tag != NULL) ? texeditor_mem_src_tag[p] : 0;
    uint16_t fid = TEXEDITOR_TAG_FILE_ID(ctag);
    uint32_t coff = TEXEDITOR_TAG_CHAR_OFF(ctag);
    uint32_t moff = TEXEDITOR_TAG_MACRO_OFF(ctag);
    uint32_t off = (coff > 0) ? coff : moff;
    int32_t cw = zmem[p + 1].cint;
    int32_t ch = zmem[p + 3].cint;
    int32_t cd = zmem[p + 2].cint;
    if (ch == 0 && cd == 0 && parent_box != TEXEDITOR_NULL) {
        ch = zmem[parent_box + 3].cint;
        cd = zmem[parent_box + 2].cint;
    }
    if (cw > 0 && (ch + cd) > 0 && fid > 0 && off > 0) {
        texeditor_dl_add_cell(dl, TEXEDITOR_RG_GID(rg), TEXEDITOR_RG_AUX(rg), fid, off, x_sp, y_sp, cw, ch, cd);
    }
}

/*
 * Traversal for an horizontal list (hlist_node)
 */
static void texeditor_extract_hlist(halfword this_box, int32_t cur_h, int32_t cur_v,
                                    texeditor_display_list_t *dl,
                                    uint32_t *active_color, uint32_t *color_stack, int *cstack_ptr,
                                    int32_t page_h)
{
    quarterword g_order = zmem[this_box + 5].hh.b1;
    quarterword g_sign = zmem[this_box + 5].hh.b0;
    real glue_ratio = zmem[this_box + 6].gr;
    int32_t base_line = cur_v;
    int32_t left_edge = cur_h;
    int32_t cur_g = 0;
    real cur_glue = 0.0;
    halfword p = zmem[this_box + 5].hh.v.RH;

    while (p != TEXEDITOR_NULL) {
        if (p < memmin || p > memmax) {
            fprintf(stderr, "DEBUG HLIST: p=%d OUT OF BOUNDS [%d, %d]\n", (int)p, (int)memmin, (int)memmax);
            break;
        }
        if (p >= himemmin) {
            /* Character node run */
            do {
                quarterword f = zmem[p].hh.b0;
                quarterword c = zmem[p].hh.b1;
                int32_t w = getcharwidth(f, c);
                int32_t h = getcharheight(f, c);
                int32_t d = getchardepth(f, c);
                uint64_t tag = (texeditor_mem_src_tag != NULL && p <= memmax) ? texeditor_mem_src_tag[p] : 0;
                uint64_t rg = (texeditor_mem_role_group != NULL && p <= memmax) ? texeditor_mem_role_group[p] : 0;

                texeditor_dl_add_glyph(dl, cur_h, cur_v, w, h, d, f, c, *active_color, tag,
                                       TEXEDITOR_RG_ROLE(rg), TEXEDITOR_RG_GID(rg));

                cur_h += w;
                p = zmem[p].hh.v.RH;
            } while (p != TEXEDITOR_NULL && p >= himemmin && p <= memmax);
            continue;
        }

        quarterword t = zmem[p].hh.b0;
        quarterword s = zmem[p].hh.b1;

        switch (t) {
        case TEXEDITOR_NODE_HLIST:
        case TEXEDITOR_NODE_VLIST:
            if (t == TEXEDITOR_NODE_HLIST) {
                texeditor_dl_maybe_emit_align_cell(dl, p, this_box, cur_h, base_line + zmem[p + 4].cint);
            }
            if (zmem[p + 5].hh.v.RH == TEXEDITOR_NULL) {
                cur_h += zmem[p + 1].cint;
            } else {
                int32_t edge = cur_h + zmem[p + 1].cint;
                int32_t shift = zmem[p + 4].cint;
                if (t == 1) {
                    texeditor_extract_vlist(p, cur_h, base_line + shift, dl,
                                            active_color, color_stack, cstack_ptr, page_h);
                } else {
                    texeditor_extract_hlist(p, cur_h, base_line + shift, dl,
                                            active_color, color_stack, cstack_ptr, page_h);
                }
                cur_h = edge;
                cur_v = base_line;
            }
            break;

        case TEXEDITOR_NODE_RULE: {
            int32_t r_ht = zmem[p + 3].cint;
            int32_t r_dp = zmem[p + 2].cint;
            int32_t r_wd = zmem[p + 1].cint;
            if (r_ht == TEXEDITOR_NULL_FLAG) r_ht = zmem[this_box + 3].cint;
            if (r_dp == TEXEDITOR_NULL_FLAG) r_dp = zmem[this_box + 2].cint;
            int32_t total_ht = r_ht + r_dp;
            if (total_ht > 0 && r_wd > 0) {
                uint64_t tag = (texeditor_mem_src_tag != NULL && p <= memmax) ? texeditor_mem_src_tag[p] : 0;
                uint64_t rg = (texeditor_mem_role_group != NULL && p <= memmax) ? texeditor_mem_role_group[p] : 0;
                texeditor_dl_add_rule(dl, cur_h, base_line + r_dp, r_wd, total_ht, *active_color, tag,
                                      TEXEDITOR_RG_ROLE(rg), TEXEDITOR_RG_GID(rg));
            }
            cur_h += r_wd;
            break;
        }

        case TEXEDITOR_NODE_LIGATURE: {
            quarterword f = zmem[p + 1].hh.b0;
            quarterword c = zmem[p + 1].hh.b1;
            int32_t w = getcharwidth(f, c);
            int32_t h = getcharheight(f, c);
            int32_t d = getchardepth(f, c);
            uint64_t tag = (texeditor_mem_src_tag != NULL && p <= memmax) ? texeditor_mem_src_tag[p] : 0;
            if (tag == 0 && p + 1 <= memmax) tag = texeditor_mem_src_tag[p + 1];
            uint64_t rg = (texeditor_mem_role_group != NULL && p <= memmax) ? texeditor_mem_role_group[p] : 0;
            if (rg == 0 && texeditor_mem_role_group != NULL && p + 1 <= memmax) rg = texeditor_mem_role_group[p + 1];

            texeditor_dl_add_glyph(dl, cur_h, cur_v, w, h, d, f, c, *active_color, tag,
                                   TEXEDITOR_RG_ROLE(rg), TEXEDITOR_RG_GID(rg));
            cur_h += w;
            break;
        }

        case TEXEDITOR_NODE_WHATSIT:
            texeditor_extract_whatsit(p, cur_h, cur_v, this_box, dl,
                                      active_color, color_stack, cstack_ptr, page_h);
            if (s == TEXEDITOR_WHATSIT_PDF_REFXFORM || s == TEXEDITOR_WHATSIT_PDF_REFXIMAGE) {
                cur_h += zmem[p + 1].cint;
            }
            break;

        case TEXEDITOR_NODE_MATH:
        case TEXEDITOR_NODE_KERN:
        case TEXEDITOR_NODE_MARGIN_KERN:
            cur_h += zmem[p + 1].cint;
            break;

        case TEXEDITOR_NODE_GLUE: {
            halfword g = zmem[p + 1].hh.v.LH;
            int32_t rule_wd = zmem[g + 1].cint - cur_g;
            if (g_sign != 0) {
                if (g_sign == 1) { /* stretching */
                    if (zmem[g].hh.b0 == g_order) {
                        cur_glue += zmem[g + 2].cint;
                        real gluetemp = glue_ratio * cur_glue;
                        if (gluetemp > 1000000000.0) gluetemp = 1000000000.0;
                        else if (gluetemp < -1000000000.0) gluetemp = -1000000000.0;
                        cur_g = zround(gluetemp);
                    }
                } else if (g_sign == 2) { /* shrinking */
                    if (zmem[g].hh.b1 == g_order) {
                        cur_glue -= zmem[g + 3].cint;
                        real gluetemp = glue_ratio * cur_glue;
                        if (gluetemp > 1000000000.0) gluetemp = 1000000000.0;
                        else if (gluetemp < -1000000000.0) gluetemp = -1000000000.0;
                        cur_g = zround(gluetemp);
                    }
                }
            }
            rule_wd += cur_g;
            if (s >= 100) { /* leaders */
                halfword lbox = zmem[p + 1].hh.v.RH;
                if (lbox != TEXEDITOR_NULL) {
                    if (zmem[lbox].hh.b0 == 2) { /* rule leader */
                        int32_t r_ht = zmem[lbox + 3].cint;
                        int32_t r_dp = zmem[lbox + 2].cint;
                        if (r_ht == TEXEDITOR_NULL_FLAG) r_ht = zmem[this_box + 3].cint;
                        if (r_dp == TEXEDITOR_NULL_FLAG) r_dp = zmem[this_box + 2].cint;
                        int32_t total_ht = r_ht + r_dp;
                        if (total_ht > 0 && rule_wd > 0) {
                            uint64_t tag = (texeditor_mem_src_tag != NULL && p <= memmax) ? texeditor_mem_src_tag[p] : 0;
                            uint64_t rg = (texeditor_mem_role_group != NULL && p <= memmax) ? texeditor_mem_role_group[p] : 0;
                            texeditor_dl_add_rule(dl, cur_h, base_line + r_dp, rule_wd, total_ht, *active_color, tag,
                                                  TEXEDITOR_RG_ROLE(rg), TEXEDITOR_RG_GID(rg));
                        }
                        cur_h += rule_wd;
                        p = zmem[p].hh.v.RH;
                        continue;
                    }
                    int32_t lwd = zmem[lbox + 1].cint;
                    if (lwd > 0 && rule_wd > 0) {
                        rule_wd += 10;
                        int32_t edge = cur_h + rule_wd;
                        int32_t lx = 0;
                        if (s == TEXEDITOR_LEADERS_A) {
                            int32_t save_h = cur_h;
                            cur_h = left_edge + lwd * ((cur_h - left_edge) / lwd);
                            if (cur_h < save_h) cur_h += lwd;
                        } else {
                            int32_t lq = rule_wd / lwd;
                            int32_t lr = rule_wd % lwd;
                            if (s == TEXEDITOR_LEADERS_C) {
                                cur_h += (lr / 2);
                            } else {
                                lx = lr / (lq + 1);
                                cur_h += ((lr - (lq - 1) * lx) / 2);
                            }
                        }
                        while (cur_h + lwd <= edge) {
                            int32_t save_h = cur_h;
                            if (zmem[lbox].hh.b0 == 1) {
                                texeditor_extract_vlist(lbox, cur_h, base_line + zmem[lbox + 4].cint, dl,
                                                        active_color, color_stack, cstack_ptr, page_h);
                            } else {
                                texeditor_extract_hlist(lbox, cur_h, base_line + zmem[lbox + 4].cint, dl,
                                                        active_color, color_stack, cstack_ptr, page_h);
                            }
                            cur_v = base_line;
                            cur_h = save_h + lwd + lx;
                        }
                        cur_h = edge - 10;
                        p = zmem[p].hh.v.RH;
                        continue;
                    }
                }
            }
            cur_h += rule_wd;
            break;
        }

        default:
            break;
        }

        p = zmem[p].hh.v.RH;
    }
}

/*
 * Traversal for a vertical list (vlist_node)
 */
static void texeditor_extract_vlist(halfword this_box, int32_t cur_h, int32_t cur_v,
                                    texeditor_display_list_t *dl,
                                    uint32_t *active_color, uint32_t *color_stack, int *cstack_ptr,
                                    int32_t page_h)
{
    quarterword g_order = zmem[this_box + 5].hh.b1;
    quarterword g_sign = zmem[this_box + 5].hh.b0;
    real glue_ratio = zmem[this_box + 6].gr;
    int32_t left_edge = cur_h;
    cur_v -= zmem[this_box + 3].cint; /* top edge of vbox */
    int32_t top_edge = cur_v;
    int32_t cur_g = 0;
    real cur_glue = 0.0;
    halfword p = zmem[this_box + 5].hh.v.RH;

    while (p != TEXEDITOR_NULL) {
        if (p < memmin || p > memmax) {
            fprintf(stderr, "DEBUG VLIST: p=%d OUT OF BOUNDS [%d, %d]\n", (int)p, (int)memmin, (int)memmax);
            break;
        }
        if (p >= himemmin) {
            p = zmem[p].hh.v.RH;
            continue;
        }

        quarterword t = zmem[p].hh.b0;
        quarterword s = zmem[p].hh.b1;

        switch (t) {
        case TEXEDITOR_NODE_HLIST:
        case TEXEDITOR_NODE_VLIST:
            if (t == TEXEDITOR_NODE_HLIST) {
                texeditor_dl_maybe_emit_align_cell(dl, p, this_box, left_edge + zmem[p + 4].cint, cur_v + zmem[p + 3].cint);
            }
            if (zmem[p + 5].hh.v.RH == TEXEDITOR_NULL) {
                cur_v += zmem[p + 3].cint + zmem[p + 2].cint;
            } else {
                cur_v += zmem[p + 3].cint;
                int32_t save_v = cur_v;
                int32_t shift = zmem[p + 4].cint;
                if (t == 1) {
                    texeditor_extract_vlist(p, left_edge + shift, cur_v, dl,
                                            active_color, color_stack, cstack_ptr, page_h);
                } else {
                    texeditor_extract_hlist(p, left_edge + shift, cur_v, dl,
                                            active_color, color_stack, cstack_ptr, page_h);
                }
                cur_v = save_v + zmem[p + 2].cint;
                cur_h = left_edge;
            }
            break;

        case TEXEDITOR_NODE_RULE: {
            int32_t r_ht = zmem[p + 3].cint;
            int32_t r_dp = zmem[p + 2].cint;
            int32_t r_wd = zmem[p + 1].cint;
            if (r_wd == TEXEDITOR_NULL_FLAG) r_wd = zmem[this_box + 1].cint;
            int32_t total_ht = r_ht + r_dp;
            cur_v += total_ht;
            if (total_ht > 0 && r_wd > 0) {
                uint64_t tag = (texeditor_mem_src_tag != NULL && p <= memmax) ? texeditor_mem_src_tag[p] : 0;
                uint64_t rg = (texeditor_mem_role_group != NULL && p <= memmax) ? texeditor_mem_role_group[p] : 0;
                texeditor_dl_add_rule(dl, cur_h, cur_v, r_wd, total_ht, *active_color, tag,
                                      TEXEDITOR_RG_ROLE(rg), TEXEDITOR_RG_GID(rg));
            }
            cur_h = left_edge;
            break;
        }

        case TEXEDITOR_NODE_WHATSIT:
            texeditor_extract_whatsit(p, cur_h, cur_v, this_box, dl,
                                      active_color, color_stack, cstack_ptr, page_h);
            if (s == TEXEDITOR_WHATSIT_PDF_REFXFORM || s == TEXEDITOR_WHATSIT_PDF_REFXIMAGE) {
                cur_v += zmem[p + 2].cint + zmem[p + 3].cint;
                cur_h = left_edge;
            }
            break;

        case TEXEDITOR_NODE_KERN:
            cur_v += zmem[p + 1].cint;
            break;

        case TEXEDITOR_NODE_GLUE: {
            halfword g = zmem[p + 1].hh.v.LH;
            int32_t rule_ht = zmem[g + 1].cint - cur_g;
            if (g_sign != 0) {
                if (g_sign == 1) { /* stretching */
                    if (zmem[g].hh.b0 == g_order) {
                        cur_glue += zmem[g + 2].cint;
                        real gluetemp = glue_ratio * cur_glue;
                        if (gluetemp > 1000000000.0) gluetemp = 1000000000.0;
                        else if (gluetemp < -1000000000.0) gluetemp = -1000000000.0;
                        cur_g = zround(gluetemp);
                    }
                } else if (g_sign == 2) { /* shrinking */
                    if (zmem[g].hh.b1 == g_order) {
                        cur_glue -= zmem[g + 3].cint;
                        real gluetemp = glue_ratio * cur_glue;
                        if (gluetemp > 1000000000.0) gluetemp = 1000000000.0;
                        else if (gluetemp < -1000000000.0) gluetemp = -1000000000.0;
                        cur_g = zround(gluetemp);
                    }
                }
            }
            rule_ht += cur_g;
            if (s >= 100) { /* leaders */
                halfword lbox = zmem[p + 1].hh.v.RH;
                if (lbox != TEXEDITOR_NULL) {
                    if (zmem[lbox].hh.b0 == 2) { /* rule leader */
                        int32_t r_wd = zmem[lbox + 1].cint;
                        if (r_wd == TEXEDITOR_NULL_FLAG) r_wd = zmem[this_box + 1].cint;
                        cur_v += rule_ht;
                        if (rule_ht > 0 && r_wd > 0) {
                            uint64_t tag = (texeditor_mem_src_tag != NULL && p <= memmax) ? texeditor_mem_src_tag[p] : 0;
                            uint64_t rg = (texeditor_mem_role_group != NULL && p <= memmax) ? texeditor_mem_role_group[p] : 0;
                            texeditor_dl_add_rule(dl, cur_h, cur_v, r_wd, rule_ht, *active_color, tag,
                                                  TEXEDITOR_RG_ROLE(rg), TEXEDITOR_RG_GID(rg));
                        }
                        cur_h = left_edge;
                        p = zmem[p].hh.v.RH;
                        continue;
                    }
                    int32_t lht = zmem[lbox + 3].cint + zmem[lbox + 2].cint;
                    if (lht > 0 && rule_ht > 0) {
                        rule_ht += 10;
                        int32_t edge = cur_v + rule_ht;
                        int32_t lx = 0;
                        if (s == TEXEDITOR_LEADERS_A) {
                            int32_t save_v = cur_v;
                            cur_v = top_edge + lht * ((cur_v - top_edge) / lht);
                            if (cur_v < save_v) cur_v += lht;
                        } else {
                            int32_t lq = rule_ht / lht;
                            int32_t lr = rule_ht % lht;
                            if (s == TEXEDITOR_LEADERS_C) {
                                cur_v += (lr / 2);
                            } else {
                                lx = lr / (lq + 1);
                                cur_v += ((lr - (lq - 1) * lx) / 2);
                            }
                        }
                        while (cur_v + lht <= edge) {
                            int32_t shift = zmem[lbox + 4].cint;
                            cur_v += zmem[lbox + 3].cint;
                            int32_t save_v = cur_v;
                            if (zmem[lbox].hh.b0 == 1) {
                                texeditor_extract_vlist(lbox, left_edge + shift, cur_v, dl,
                                                        active_color, color_stack, cstack_ptr, page_h);
                            } else {
                                texeditor_extract_hlist(lbox, left_edge + shift, cur_v, dl,
                                                        active_color, color_stack, cstack_ptr, page_h);
                            }
                            cur_h = left_edge;
                            cur_v = save_v - zmem[lbox + 3].cint + lht + lx;
                        }
                        cur_v = edge - 10;
                        p = zmem[p].hh.v.RH;
                        continue;
                    }
                }
            }
            cur_v += rule_ht;
            break;
        }

        default:
            break;
        }

        p = zmem[p].hh.v.RH;
    }
}

/*
 * Repair source tags for words that were hyphenated or reconstructed by TeX's line_break
 * where individual character nodes lost their src_tag (char_offset == 0).
 */
static void texeditor_dl_repair_unmapped_tags(texeditor_display_list_t *dl)
{
    if (!dl || dl->glyph_count == 0) return;

    for (size_t i = 0; i < dl->glyph_count; i++) {
        uint64_t tag = dl->glyphs[i].src_tag;
        uint32_t coff = TEXEDITOR_TAG_CHAR_OFF(tag);
        if (coff != 0 || dl->glyphs[i].role > 0) continue;

        /* Find extent of untagged run: [i .. j - 1] */
        size_t j = i;
        while (j < dl->glyph_count &&
               TEXEDITOR_TAG_CHAR_OFF(dl->glyphs[j].src_tag) == 0 &&
               dl->glyphs[j].role == 0) {
            j++;
        }

        /* Determine originating file_id and base offset from predecessor or successor */
        uint16_t fid = 0;
        uint32_t base_off = 0;
        int have_prev = 0;

        /* Look backward up to 16 glyphs to find the nearest predecessor with a valid tag */
        for (ssize_t b = (ssize_t)i - 1; b >= 0 && b >= (ssize_t)i - 16; b--) {
            uint64_t prev_tag = dl->glyphs[b].src_tag;
            uint16_t prev_fid = TEXEDITOR_TAG_FILE_ID(prev_tag);
            uint32_t prev_coff = TEXEDITOR_TAG_CHAR_OFF(prev_tag);
            if (prev_fid > 0 && prev_coff > 0) {
                fid = prev_fid;
                base_off = prev_coff;
                have_prev = 1;
                break;
            }
        }

        if (!have_prev) {
            /* Without a tagged predecessor in the text flow, untagged glyphs are
             * macro-generated boilerplate (e.g. Chapter titles, running heads)
             * and MUST NOT be falsely matched against source file characters. */
            i = j - 1;
            continue;
        }

        if (fid == 0 || fid > (uint16_t)texeditor_vfs_file_count || !texeditor_vfs_files[fid - 1].in_use) {
            i = j - 1;
            continue;
        }

        const char *src = (const char *)texeditor_vfs_files[fid - 1].data;
        size_t src_len = texeditor_vfs_files[fid - 1].len;
        if (!src || src_len == 0) {
            i = j - 1;
            continue;
        }

        size_t scan_pos = (base_off + 1 < src_len) ? (base_off + 1) : 0;

        for (size_t k = i; k < j; k++) {
            uint8_t c = (uint8_t)dl->glyphs[k].char_code;
            uint32_t orig_moff = TEXEDITOR_TAG_MACRO_OFF(dl->glyphs[k].src_tag);

            /* Check if this is an automatic discretionary hyphen inserted by TeX at line break */
            if (c == '-' || c == 45) {
                size_t p = scan_pos;
                while (p < src_len && (src[p] == ' ' || src[p] == '\t' || src[p] == '\r' || src[p] == '\n')) {
                    p++;
                }
                if (p < src_len && src[p] == '-') {
                    dl->glyphs[k].src_tag = TEXEDITOR_TAG_MAKE(fid, orig_moff, (uint32_t)p);
                    scan_pos = p + 1;
                    continue;
                }
                if (p + 1 < src_len && src[p] == '\\' && src[p + 1] == '-') {
                    dl->glyphs[k].src_tag = TEXEDITOR_TAG_MAKE_EX(fid, orig_moff, (uint32_t)p, 1);
                    scan_pos = p + 2;
                    continue;
                }
                /* TeX discretionary hyphen: tag to previous source offset, do not advance scan_pos */
                uint32_t tag_off = (scan_pos > 0) ? (uint32_t)(scan_pos - 1) : base_off;
                dl->glyphs[k].src_tag = TEXEDITOR_TAG_MAKE(fid, orig_moff, tag_off);
                continue;
            }

            size_t max_scan = scan_pos + 16;
            if (max_scan > src_len) max_scan = src_len;
            size_t p = scan_pos;
            int matched = 0;

            while (p < max_scan) {
                char sc = src[p];
                if (sc == ' ' || sc == '\t' || sc == '\r' || sc == '\n' || sc == '~') {
                    p++;
                    continue;
                }
                /* Direct character match */
                if ((uint8_t)sc == c) {
                    dl->glyphs[k].src_tag = TEXEDITOR_TAG_MAKE(fid, orig_moff, (uint32_t)p);
                    scan_pos = p + 1;
                    matched = 1;
                    break;
                }
                /* Standard TeX ligatures */
                if (c == 12 && sc == 'f' && p + 1 < src_len && src[p + 1] == 'i') { /* fi */
                    dl->glyphs[k].src_tag = TEXEDITOR_TAG_MAKE(fid, orig_moff, (uint32_t)p);
                    scan_pos = p + 2;
                    matched = 1;
                    break;
                }
                if (c == 13 && sc == 'f' && p + 1 < src_len && src[p + 1] == 'l') { /* fl */
                    dl->glyphs[k].src_tag = TEXEDITOR_TAG_MAKE(fid, orig_moff, (uint32_t)p);
                    scan_pos = p + 2;
                    matched = 1;
                    break;
                }
                if (c == 11 && sc == 'f' && p + 1 < src_len && src[p + 1] == 'f') { /* ff */
                    dl->glyphs[k].src_tag = TEXEDITOR_TAG_MAKE(fid, orig_moff, (uint32_t)p);
                    scan_pos = p + 2;
                    matched = 1;
                    break;
                }
                if (c == 14 && sc == 'f' && p + 2 < src_len && src[p + 1] == 'f' && src[p + 2] == 'i') { /* ffi */
                    dl->glyphs[k].src_tag = TEXEDITOR_TAG_MAKE(fid, orig_moff, (uint32_t)p);
                    scan_pos = p + 3;
                    matched = 1;
                    break;
                }
                if (c == 15 && sc == 'f' && p + 2 < src_len && src[p + 1] == 'f' && src[p + 2] == 'l') { /* ffl */
                    dl->glyphs[k].src_tag = TEXEDITOR_TAG_MAKE(fid, orig_moff, (uint32_t)p);
                    scan_pos = p + 3;
                    matched = 1;
                    break;
                }
                /* TeX command/macro in source text, e.g. \textsf{...} or \-; do not cross \begin/\end */
                if (sc == '\\') {
                    if ((p + 4 <= src_len && strncmp(src + p, "\\end", 4) == 0 &&
                         !(p + 4 < src_len && ((src[p + 4] >= 'a' && src[p + 4] <= 'z') || (src[p + 4] >= 'A' && src[p + 4] <= 'Z')))) ||
                        (p + 6 <= src_len && strncmp(src + p, "\\begin", 6) == 0 &&
                         !(p + 6 < src_len && ((src[p + 6] >= 'a' && src[p + 6] <= 'z') || (src[p + 6] >= 'A' && src[p + 6] <= 'Z'))))) {
                        break;
                    }
                    p++;
                    if (p < max_scan && src[p] == '-') {
                        p++;
                    } else {
                        while (p < max_scan && ((src[p] >= 'a' && src[p] <= 'z') || (src[p] >= 'A' && src[p] <= 'Z'))) {
                            p++;
                        }
                    }
                    continue;
                }
                if (sc == '{' || sc == '}') {
                    p++;
                    continue;
                }
                /* Stop at first non-matching text character so boilerplate never steals unrelated tokens */
                break;
            }
            if (!matched) {
                break;
            }
        }

        i = j - 1;
    }
}

/*
 * Main display-list extraction entry point: walks box p (\box255)
 */
texeditor_display_list_t *texeditor_extract_display_list(halfword p, int shipping_page)
{
    (void)shipping_page;
    if (iniversion || p == TEXEDITOR_NULL || zmem == NULL) {
        return NULL;
    }
    if (!texeditor_dl_initialized) {
        texeditor_dl_init();
    }
    if (!texeditor_is_dl_enabled()) {
        return NULL;
    }

    uint64_t t0 = texeditor_dl_now_ns();
    texeditor_display_list_t *dl = &texeditor_current_dl;
    dl->glyph_count = 0;
    dl->rule_count = 0;
    dl->special_count = 0;
    dl->cell_count = 0;
    texeditor_cur_matrix.a = 1.0; texeditor_cur_matrix.b = 0.0;
    texeditor_cur_matrix.c = 0.0; texeditor_cur_matrix.d = 1.0;
    texeditor_cur_matrix.e = 0.0; texeditor_cur_matrix.f = 0.0;
    texeditor_matrix_stack_ptr = 0;

    int32_t h_off = zeqtb[TEXEDITOR_EQTB_PDFHORIGIN].cint + zeqtb[TEXEDITOR_EQTB_HOFFSET].cint;
    int32_t v_off = zeqtb[TEXEDITOR_EQTB_PDFVORIGIN].cint + zeqtb[TEXEDITOR_EQTB_VOFFSET].cint;
    int32_t page_w = zeqtb[TEXEDITOR_EQTB_PDFPAGEWIDTH].cint != 0 ? zeqtb[TEXEDITOR_EQTB_PDFPAGEWIDTH].cint : (zmem[p + 1].cint + 2 * h_off);
    int32_t page_h = zeqtb[TEXEDITOR_EQTB_PDFPAGEHEIGHT].cint != 0 ? zeqtb[TEXEDITOR_EQTB_PDFPAGEHEIGHT].cint : (zmem[p + 3].cint + zmem[p + 2].cint + 2 * v_off);

    dl->page_num = (int)totalpages + 1;
    dl->page_width_sp = page_w;
    dl->page_height_sp = page_h;
    dl->applied_edit_seq = (uint32_t)texeditor_dl_edit_log_len;

    uint32_t active_color = 0x000000FF;
    if (colstacks_used > 0 && colstacks[0].page_current != NULL) {
        active_color = texeditor_parse_color(colstacks[0].page_current);
    }
    uint32_t color_stack[TEXEDITOR_COLOR_STACK_CAP];
    int cstack_ptr = 0;

    int32_t start_h = h_off;
    int32_t start_v = zmem[p + 3].cint + v_off;

    if (zmem[p].hh.b0 == 1) {
        texeditor_extract_vlist(p, start_h, start_v, dl,
                                &active_color, color_stack, &cstack_ptr, page_h);
    } else {
        texeditor_extract_hlist(p, start_h, start_v, dl,
                                &active_color, color_stack, &cstack_ptr, page_h);
    }

    texeditor_dl_repair_unmapped_tags(dl);

    uint64_t t1 = texeditor_dl_now_ns();
    dl->extract_us = (double)(t1 - t0) / 1000.0;

    if (texeditor_dl_page_stat_count < TEXEDITOR_MAX_DL_PAGES) {
        texeditor_dl_page_stat_t *st = &texeditor_dl_page_stats[texeditor_dl_page_stat_count++];
        st->page_num = dl->page_num;
        st->glyph_count = dl->glyph_count;
        st->rule_count = dl->rule_count;
        st->special_count = dl->special_count;
        st->extract_us = dl->extract_us;
    }

    /* Cache display list for multi-page random access & IPC queries (LRU bounded) */
    if (dl->page_num >= 1 && dl->page_num < TEXEDITOR_MAX_CACHED_PAGES) {
        texeditor_dl_update_summary_from_dl(dl->page_num, dl);
        if (!texeditor_page_cache_valid[dl->page_num]) {
            texeditor_page_cache_loaded_count++;
        }
        texeditor_dl_copy(&texeditor_page_cache[dl->page_num], dl);
        texeditor_page_cache_valid[dl->page_num] = 1;
        texeditor_page_lru_tick[dl->page_num] = ++texeditor_page_lru_clock;
        texeditor_dl_evict_if_needed(dl->page_num);
    }

    /* Auto-dump JSON if specified in environment */
    const char *dump_path = getenv("TEXEDITOR_DL_DUMP");
    if (dump_path != NULL && *dump_path != '\0') {
        texeditor_dump_display_list_json(dump_path);
    }

    const char *bin_dump_path = getenv("TEXEDITOR_DL_BIN_DUMP");
    if (bin_dump_path != NULL && *bin_dump_path != '\0') {
        texeditor_dump_display_list_binary(bin_dump_path);
    }

    return dl;
}

static void texeditor_dl_adjust_one(texeditor_display_list_t *dl, uint16_t file_id, size_t edit_offset, size_t delete_len, size_t insert_len);

static void texeditor_dl_catch_up(texeditor_display_list_t *dl)
{
    if (!dl) return;
    uint32_t target_seq = (uint32_t)texeditor_dl_edit_log_len;
    if (dl->applied_edit_seq >= target_seq) return;
    for (uint32_t seq = dl->applied_edit_seq; seq < target_seq; seq++) {
        const texeditor_dl_edit_record_t *rec = &texeditor_dl_edit_log[seq];
        texeditor_dl_adjust_one(dl, rec->file_id, rec->edit_offset, rec->delete_len, rec->insert_len);
    }
    dl->applied_edit_seq = target_seq;
}

const texeditor_display_list_t *texeditor_get_last_display_list(void)
{
    texeditor_dl_catch_up(&texeditor_current_dl);
    return &texeditor_current_dl;
}

const texeditor_display_list_t *texeditor_get_page_display_list(int page_num)
{
    if (page_num >= 1 && page_num < TEXEDITOR_MAX_CACHED_PAGES && texeditor_page_cache_valid[page_num]) {
        texeditor_page_lru_tick[page_num] = ++texeditor_page_lru_clock;
        texeditor_dl_catch_up(&texeditor_page_cache[page_num]);
        return &texeditor_page_cache[page_num];
    }
    return NULL;
}

int texeditor_get_total_pages(void)
{
    int max_p = 1;
    for (int p = 1; p < TEXEDITOR_MAX_CACHED_PAGES; p++) {
        if (texeditor_page_summary[p].valid || texeditor_page_cache_valid[p]) {
            max_p = p;
        }
    }
    return max_p;
}

void texeditor_invalidate_cached_pages_after(int last_valid_page)
{
    for (int p = last_valid_page + 1; p < TEXEDITOR_MAX_CACHED_PAGES; p++) {
        texeditor_page_summary[p].valid = 0;
        texeditor_page_summary[p].span_count = 0;
        if (texeditor_page_cache_valid[p]) {
            texeditor_dl_free_slot_buffers(&texeditor_page_cache[p]);
            texeditor_page_cache_valid[p] = 0;
            texeditor_page_lru_tick[p] = 0;
            if (texeditor_page_cache_loaded_count > 0) {
                texeditor_page_cache_loaded_count--;
            }
        }
    }
}

static uint32_t texeditor_shift_u32_offset(uint32_t off, size_t edit_offset, size_t delete_len, size_t insert_len, uint32_t max_val);

static void texeditor_dl_summary_catch_up(int page_num)
{
    if (page_num < 1 || page_num >= TEXEDITOR_MAX_CACHED_PAGES) return;
    texeditor_page_summary_t *sum = &texeditor_page_summary[page_num];
    if (!sum->valid) return;
    uint32_t target_seq = (uint32_t)texeditor_dl_edit_log_len;
    if (sum->applied_edit_seq >= target_seq) return;
    for (uint32_t seq = sum->applied_edit_seq; seq < target_seq; seq++) {
        const texeditor_dl_edit_record_t *rec = &texeditor_dl_edit_log[seq];
        if (rec->file_id == 0 || rec->delete_len == rec->insert_len) continue;
        for (uint8_t si = 0; si < sum->span_count; si++) {
            if (sum->spans[si].file_id != rec->file_id) continue;
            sum->spans[si].min_offset = texeditor_shift_u32_offset(
                sum->spans[si].min_offset, rec->edit_offset, rec->delete_len, rec->insert_len, 0xFFFFFFU);
            sum->spans[si].max_offset = texeditor_shift_u32_offset(
                sum->spans[si].max_offset, rec->edit_offset, rec->delete_len, rec->insert_len, 0xFFFFFFU);
        }
    }
    sum->applied_edit_seq = target_seq;
}

static const texeditor_page_file_span_t *texeditor_dl_summary_span_for_file(int page_num, uint16_t file_id)
{
    if (page_num < 1 || page_num >= TEXEDITOR_MAX_CACHED_PAGES) return NULL;
    texeditor_dl_summary_catch_up(page_num);
    const texeditor_page_summary_t *sum = &texeditor_page_summary[page_num];
    if (!sum->valid || sum->span_count == 0) return NULL;
    if (file_id == 0) return &sum->spans[0];
    for (uint8_t i = 0; i < sum->span_count; i++) {
        if (sum->spans[i].file_id == file_id) return &sum->spans[i];
    }
    return NULL;
}

int texeditor_dl_find_candidate_pages(uint16_t file_id, uint32_t char_offset, int *out_pages, int max_out)
{
    if (!out_pages || max_out <= 0 || char_offset == 0) return 0;
    int max_p = texeditor_get_total_pages();
    if (max_p < 1) return 0;
    if (max_p >= TEXEDITOR_MAX_CACHED_PAGES) max_p = TEXEDITOR_MAX_CACHED_PAGES - 1;

    typedef struct {
        int page;
        uint32_t dist;
        uint32_t span;
    } cand_t;
    cand_t best[8];
    int nbest = 0;
    int cap = max_out < 8 ? max_out : 8;

    /* Fast path: binary search when file_id appears monotonically across pages [1..max_p] */
    int used_bsearch = 0;
    if (file_id > 0 && max_p >= 16) {
        const texeditor_page_file_span_t *s_first = texeditor_dl_summary_span_for_file(1, file_id);
        const texeditor_page_file_span_t *s_mid = texeditor_dl_summary_span_for_file(max_p / 2, file_id);
        const texeditor_page_file_span_t *s_last = texeditor_dl_summary_span_for_file(max_p, file_id);
        if (s_first && s_mid && s_last &&
            s_first->min_offset <= s_mid->min_offset && s_mid->min_offset <= s_last->min_offset) {
            int lo = 1, hi = max_p, ans = 1;
            while (lo <= hi) {
                int mid = lo + (hi - lo) / 2;
                const texeditor_page_file_span_t *sm = texeditor_dl_summary_span_for_file(mid, file_id);
                if (!sm) { ans = 0; break; }
                if (sm->min_offset <= char_offset) {
                    ans = mid;
                    lo = mid + 1;
                } else {
                    hi = mid - 1;
                }
            }
            if (ans > 0) {
                int w_lo = ans - 2;
                int w_hi = ans + 2;
                if (w_lo < 1) w_lo = 1;
                if (w_hi > max_p) w_hi = max_p;
                const texeditor_page_file_span_t *sa = texeditor_dl_summary_span_for_file(ans, file_id);
                if (sa && char_offset >= sa->min_offset && char_offset <= sa->max_offset) {
                    used_bsearch = 1;
                    for (int p = w_lo; p <= w_hi; p++) {
                        const texeditor_page_file_span_t *sp = texeditor_dl_summary_span_for_file(p, file_id);
                        if (!sp) continue;
                        uint32_t dist = 0;
                        if (char_offset < sp->min_offset) dist = sp->min_offset - char_offset;
                        else if (char_offset > sp->max_offset) dist = char_offset - sp->max_offset;
                        uint32_t span = (sp->max_offset >= sp->min_offset) ? (sp->max_offset - sp->min_offset) : 0;
                        cand_t c = { p, dist, span };
                        int pos = nbest;
                        while (pos > 0 && (c.dist < best[pos - 1].dist ||
                               (c.dist == best[pos - 1].dist && c.span < best[pos - 1].span))) {
                            if (pos < cap) best[pos] = best[pos - 1];
                            pos--;
                        }
                        if (pos < cap) {
                            best[pos] = c;
                            if (nbest < cap) nbest++;
                        }
                    }
                }
            }
        }
    }

    if (!used_bsearch) {
        for (int p = 1; p <= max_p; p++) {
            const texeditor_page_file_span_t *sp = texeditor_dl_summary_span_for_file(p, file_id);
            if (!sp) continue;
            uint32_t dist = 0;
            if (char_offset < sp->min_offset) dist = sp->min_offset - char_offset;
            else if (char_offset > sp->max_offset) dist = char_offset - sp->max_offset;
            uint32_t span = (sp->max_offset >= sp->min_offset) ? (sp->max_offset - sp->min_offset) : 0;
            cand_t c = { p, dist, span };
            int pos = nbest;
            while (pos > 0 && (c.dist < best[pos - 1].dist ||
                   (c.dist == best[pos - 1].dist && c.span < best[pos - 1].span))) {
                if (pos < cap) best[pos] = best[pos - 1];
                pos--;
            }
            if (pos < cap) {
                best[pos] = c;
                if (nbest < cap) nbest++;
            }
        }
    }

    for (int i = 0; i < nbest; i++) {
        out_pages[i] = best[i].page;
    }
    return nbest;
}

static uint32_t texeditor_shift_u32_offset(uint32_t off, size_t edit_offset, size_t delete_len, size_t insert_len, uint32_t max_val)
{
    if (off == 0) return 0;
    if ((size_t)off < edit_offset) return off;
    if ((size_t)off >= edit_offset + delete_len) {
        ssize_t delta = (ssize_t)insert_len - (ssize_t)delete_len;
        ssize_t shifted = (ssize_t)off + delta;
        if (shifted < 1) shifted = 1;
        if (shifted > (ssize_t)max_val) shifted = (ssize_t)max_val;
        return (uint32_t)shifted;
    }
    size_t clamped = (edit_offset > 0) ? edit_offset : 1;
    if (clamped > (size_t)max_val) clamped = (size_t)max_val;
    return (uint32_t)clamped;
}

uint64_t texeditor_dl_shift_tag(uint64_t tag, uint16_t file_id, size_t edit_offset, size_t delete_len, size_t insert_len)
{
    if (tag == 0 || file_id == 0 || delete_len == insert_len) return tag;
    if (TEXEDITOR_TAG_FILE_ID(tag) != file_id) return tag;
    uint32_t char_off = texeditor_shift_u32_offset(TEXEDITOR_TAG_CHAR_OFF(tag), edit_offset, delete_len, insert_len, 0xFFFFFFU);
    uint32_t macro_off = texeditor_shift_u32_offset(TEXEDITOR_TAG_MACRO_OFF(tag), edit_offset, delete_len, insert_len, 0xFFFFFFU);
    int is_cs = TEXEDITOR_TAG_IS_CS(tag);
    return TEXEDITOR_TAG_MAKE_EX(file_id, macro_off, char_off, is_cs);
}

static void texeditor_dl_adjust_one(texeditor_display_list_t *dl, uint16_t file_id, size_t edit_offset, size_t delete_len, size_t insert_len)
{
    if (!dl) return;
    for (size_t i = 0; i < dl->glyph_count; i++) {
        dl->glyphs[i].src_tag = texeditor_dl_shift_tag(dl->glyphs[i].src_tag, file_id, edit_offset, delete_len, insert_len);
    }
    for (size_t i = 0; i < dl->rule_count; i++) {
        dl->rules[i].src_tag = texeditor_dl_shift_tag(dl->rules[i].src_tag, file_id, edit_offset, delete_len, insert_len);
    }
    for (size_t i = 0; i < dl->special_count; i++) {
        dl->specials[i].src_tag = texeditor_dl_shift_tag(dl->specials[i].src_tag, file_id, edit_offset, delete_len, insert_len);
    }
    for (size_t i = 0; i < dl->cell_count; i++) {
        texeditor_align_cell_t *c = &dl->cells[i];
        if (c->file_id != file_id) continue;
        c->cmd_offset = texeditor_shift_u32_offset(c->cmd_offset, edit_offset, delete_len, insert_len, 0xFFFFFFFFU);
    }
}

void texeditor_dl_adjust_offsets(uint16_t file_id, size_t edit_offset, size_t delete_len, size_t insert_len)
{
    if (file_id == 0 || delete_len == insert_len) return;
    if (texeditor_dl_edit_log_len >= texeditor_dl_edit_log_cap) {
        size_t next_cap = (texeditor_dl_edit_log_cap == 0) ? 64 : (texeditor_dl_edit_log_cap * 2);
        texeditor_dl_edit_record_t *next_log = (texeditor_dl_edit_record_t *)realloc(
            texeditor_dl_edit_log, next_cap * sizeof(texeditor_dl_edit_record_t));
        if (next_log != NULL) {
            texeditor_dl_edit_log = next_log;
            texeditor_dl_edit_log_cap = next_cap;
        }
    }
    if (texeditor_dl_edit_log_len < texeditor_dl_edit_log_cap) {
        texeditor_dl_edit_log[texeditor_dl_edit_log_len++] = (texeditor_dl_edit_record_t){
            .file_id = file_id,
            .edit_offset = edit_offset,
            .delete_len = delete_len,
            .insert_len = insert_len
        };
    }
}

uint32_t texeditor_dl_get_edit_seq(void)
{
    return (uint32_t)texeditor_dl_edit_log_len;
}

uint64_t texeditor_dl_replay_tag_edits(uint64_t tag, uint32_t from_seq)
{
    if (tag == 0) return 0;
    uint64_t cur = tag;
    for (size_t i = (size_t)from_seq; i < texeditor_dl_edit_log_len; i++) {
        const texeditor_dl_edit_record_t *rec = &texeditor_dl_edit_log[i];
        cur = texeditor_dl_shift_tag(cur, rec->file_id, rec->edit_offset, rec->delete_len, rec->insert_len);
    }
    return cur;
}

void texeditor_dl_reset_edit_log(void)
{
    if (texeditor_dl_edit_log_len > 0) {
        texeditor_dl_catch_up(&texeditor_current_dl);
        for (int p = 1; p < TEXEDITOR_MAX_CACHED_PAGES; p++) {
            if (texeditor_page_cache_valid[p]) {
                texeditor_dl_catch_up(&texeditor_page_cache[p]);
            }
            if (texeditor_page_summary[p].valid) {
                texeditor_dl_summary_catch_up(p);
            }
        }
    }
    texeditor_dl_edit_log_len = 0;
    texeditor_current_dl.applied_edit_seq = 0;
    for (int p = 0; p < TEXEDITOR_MAX_CACHED_PAGES; p++) {
        texeditor_page_cache[p].applied_edit_seq = 0;
        texeditor_page_summary[p].applied_edit_seq = 0;
    }
}

static void texeditor_serialize_fonts_json(FILE *f, const texeditor_display_list_t *dl, int pretty)
{
    uint8_t used[2048];
    memset(used, 0, sizeof(used));
    for (size_t i = 0; i < dl->glyph_count; i++) {
        uint16_t fid = dl->glyphs[i].font_id;
        if (fid < sizeof(used)) {
            used[fid] = 1;
        }
    }
    fprintf(f, pretty ? "  ],\n  \"fonts\": [\n" : "],\"fonts\":[");
    int first_font = 1;
    int max_f = (int)fontptr;
    if (max_f >= 2048) max_f = 2047;
    for (int fid = 1; fid <= max_f; fid++) {
        if (!used[fid]) continue;
        char fname[128];
        size_t flen = 0;
        strnumber sn = fontname[fid];
        if (sn > 0 && sn < strptr) {
            poolpointer p0 = strstart[sn];
            poolpointer p1 = strstart[sn + 1];
            for (poolpointer p = p0; p < p1 && flen + 1 < sizeof(fname); p++) {
                char ch = (char)strpool[p];
                if (ch != '"' && ch != '\\') {
                    fname[flen++] = ch;
                }
            }
        }
        fname[flen] = '\0';
        int32_t sz_sp = (int32_t)fontsize[fid];
        int32_t dsz_sp = (int32_t)fontdsize[fid];
        if (pretty) {
            if (!first_font) fprintf(f, ",\n");
            fprintf(f, "    {\"id\": %d, \"name\": \"%s\", \"size_sp\": %d, \"dsize_sp\": %d}",
                    fid, fname, (int)sz_sp, (int)dsz_sp);
        } else {
            fprintf(f, "%s{\"id\":%d,\"name\":\"%s\",\"size_sp\":%d,\"dsize_sp\":%d}",
                    first_font ? "" : ",", fid, fname, (int)sz_sp, (int)dsz_sp);
        }
        first_font = 0;
    }
    if (pretty && !first_font) fprintf(f, "\n");
}

void texeditor_serialize_display_list_json(FILE *f, const texeditor_display_list_t *dl)
{
    if (!f || !dl) return;

    fprintf(f, "{\n");
    fprintf(f, "  \"page_num\": %d,\n", dl->page_num);
    fprintf(f, "  \"page_width_sp\": %d,\n", (int)dl->page_width_sp);
    fprintf(f, "  \"page_height_sp\": %d,\n", (int)dl->page_height_sp);
    fprintf(f, "  \"extract_us\": %.2f,\n", dl->extract_us);
    fprintf(f, "  \"glyph_count\": %zu,\n", dl->glyph_count);
    fprintf(f, "  \"rule_count\": %zu,\n", dl->rule_count);
    fprintf(f, "  \"special_count\": %zu,\n", dl->special_count);
    fprintf(f, "  \"cell_count\": %zu,\n", dl->cell_count);

    fprintf(f, "  \"glyphs\": [\n");
    for (size_t i = 0; i < dl->glyph_count; i++) {
        const texeditor_display_glyph_t *g = &dl->glyphs[i];
        fprintf(f, "    {\"x_sp\": %d, \"y_sp\": %d, \"width_sp\": %d, \"height_sp\": %d, \"depth_sp\": %d, "
                   "\"font_id\": %u, \"char_code\": %u, \"color_rgba\": \"0x%08x\", "
                   "\"src_tag\": \"0x%016llx\", \"file_id\": %u, \"macro_offset\": %u, \"char_offset\": %u, "
                   "\"role\": %u, \"group_id\": %u}%s\n",
                   (int)g->x_sp, (int)g->y_sp, (int)g->width_sp, (int)g->height_sp, (int)g->depth_sp,
                   (unsigned)g->font_id, (unsigned)g->char_code, (unsigned)g->color_rgba,
                   (unsigned long long)g->src_tag,
                   (unsigned)TEXEDITOR_TAG_FILE_ID(g->src_tag),
                   (unsigned)TEXEDITOR_TAG_MACRO_OFF(g->src_tag),
                   (unsigned)TEXEDITOR_TAG_CHAR_OFF(g->src_tag),
                   (unsigned)g->role,
                   (unsigned)g->group_id,
                   (i + 1 < dl->glyph_count) ? "," : "");
    }

    fprintf(f, "  ],\n  \"rules\": [\n");
    for (size_t i = 0; i < dl->rule_count; i++) {
        const texeditor_display_rule_t *r = &dl->rules[i];
        fprintf(f, "    {\"x_sp\": %d, \"y_sp\": %d, \"width_sp\": %d, \"height_sp\": %d, "
                   "\"color_rgba\": \"0x%08x\", \"src_tag\": \"0x%016llx\", "
                   "\"file_id\": %u, \"macro_offset\": %u, \"char_offset\": %u, "
                   "\"role\": %u, \"group_id\": %u}%s\n",
                   (int)r->x_sp, (int)r->y_sp, (int)r->width_sp, (int)r->height_sp,
                   (unsigned)r->color_rgba, (unsigned long long)r->src_tag,
                   (unsigned)TEXEDITOR_TAG_FILE_ID(r->src_tag),
                   (unsigned)TEXEDITOR_TAG_MACRO_OFF(r->src_tag),
                   (unsigned)TEXEDITOR_TAG_CHAR_OFF(r->src_tag),
                   (unsigned)r->role,
                   (unsigned)r->group_id,
                   (i + 1 < dl->rule_count) ? "," : "");
    }

    fprintf(f, "  ],\n  \"specials\": [\n");
    for (size_t i = 0; i < dl->special_count; i++) {
        const texeditor_display_special_t *s = &dl->specials[i];
        fprintf(f, "    {\"x_sp\": %d, \"y_sp\": %d, \"width_sp\": %d, \"height_sp\": %d, "
                   "\"special_type\": %u, \"src_tag\": \"0x%016llx\", "
                   "\"file_id\": %u, \"macro_offset\": %u, \"char_offset\": %u}%s\n",
                   (int)s->x_sp, (int)s->y_sp, (int)s->width_sp, (int)s->height_sp,
                   (unsigned)s->special_type, (unsigned long long)s->src_tag,
                   (unsigned)TEXEDITOR_TAG_FILE_ID(s->src_tag),
                   (unsigned)TEXEDITOR_TAG_MACRO_OFF(s->src_tag),
                   (unsigned)TEXEDITOR_TAG_CHAR_OFF(s->src_tag),
                   (i + 1 < dl->special_count) ? "," : "");
    }
    texeditor_serialize_fonts_json(f, dl, 1);
    fprintf(f, "  ],\n  \"cells\": [\n");
    for (size_t i = 0; i < dl->cell_count; i++) {
        const texeditor_align_cell_t *c = &dl->cells[i];
        fprintf(f, "    {\"group_id\": %u, \"align_id\": %u, \"file_id\": %u, \"cmd_offset\": %u, "
                   "\"x_sp\": %d, \"y_sp\": %d, \"width_sp\": %d, \"height_sp\": %d, \"depth_sp\": %d}%s\n",
                   (unsigned)c->group_id, (unsigned)c->align_id, (unsigned)c->file_id, (unsigned)c->cmd_offset,
                   (int)c->x_sp, (int)c->y_sp, (int)c->width_sp, (int)c->height_sp, (int)c->depth_sp,
                   (i + 1 < dl->cell_count) ? "," : "");
    }
    fprintf(f, "  ]\n}\n");
}

void texeditor_serialize_display_list_json_compact(FILE *f, const texeditor_display_list_t *dl)
{
    if (!f) return;
    if (!dl) {
        fprintf(f, "null");
        return;
    }
    fprintf(f, "{\"page_num\":%d,\"page_width_sp\":%d,\"page_height_sp\":%d,\"extract_us\":%.2f,"
               "\"glyph_count\":%zu,\"rule_count\":%zu,\"special_count\":%zu,\"cell_count\":%zu,\"glyphs\":[",
            dl->page_num, (int)dl->page_width_sp, (int)dl->page_height_sp, dl->extract_us,
            dl->glyph_count, dl->rule_count, dl->special_count, dl->cell_count);
    for (size_t i = 0; i < dl->glyph_count; i++) {
        const texeditor_display_glyph_t *g = &dl->glyphs[i];
        fprintf(f, "%s{\"x_sp\":%d,\"y_sp\":%d,\"width_sp\":%d,\"height_sp\":%d,\"depth_sp\":%d,"
                   "\"font_id\":%u,\"char_code\":%u,\"color_rgba\":\"0x%08x\","
                   "\"src_tag\":\"0x%016llx\",\"file_id\":%u,\"macro_offset\":%u,\"char_offset\":%u,"
                   "\"role\":%u,\"group_id\":%u}",
                   (i > 0 ? "," : ""),
                   (int)g->x_sp, (int)g->y_sp, (int)g->width_sp, (int)g->height_sp, (int)g->depth_sp,
                   (unsigned)g->font_id, (unsigned)g->char_code, (unsigned)g->color_rgba,
                   (unsigned long long)g->src_tag,
                   (unsigned)TEXEDITOR_TAG_FILE_ID(g->src_tag),
                   (unsigned)TEXEDITOR_TAG_MACRO_OFF(g->src_tag),
                   (unsigned)TEXEDITOR_TAG_CHAR_OFF(g->src_tag),
                   (unsigned)g->role,
                   (unsigned)g->group_id);
    }
    fprintf(f, "],\"rules\":[");
    for (size_t i = 0; i < dl->rule_count; i++) {
        const texeditor_display_rule_t *r = &dl->rules[i];
        fprintf(f, "%s{\"x_sp\":%d,\"y_sp\":%d,\"width_sp\":%d,\"height_sp\":%d,"
                   "\"color_rgba\":\"0x%08x\",\"src_tag\":\"0x%016llx\","
                   "\"file_id\":%u,\"macro_offset\":%u,\"char_offset\":%u,"
                   "\"role\":%u,\"group_id\":%u}",
                   (i > 0 ? "," : ""),
                   (int)r->x_sp, (int)r->y_sp, (int)r->width_sp, (int)r->height_sp,
                   (unsigned)r->color_rgba, (unsigned long long)r->src_tag,
                   (unsigned)TEXEDITOR_TAG_FILE_ID(r->src_tag),
                   (unsigned)TEXEDITOR_TAG_MACRO_OFF(r->src_tag),
                   (unsigned)TEXEDITOR_TAG_CHAR_OFF(r->src_tag),
                   (unsigned)r->role,
                   (unsigned)r->group_id);
    }
    fprintf(f, "],\"specials\":[");
    for (size_t i = 0; i < dl->special_count; i++) {
        const texeditor_display_special_t *s = &dl->specials[i];
        fprintf(f, "%s{\"x_sp\":%d,\"y_sp\":%d,\"width_sp\":%d,\"height_sp\":%d,"
                   "\"special_type\":%u,\"src_tag\":\"0x%016llx\","
                   "\"file_id\":%u,\"macro_offset\":%u,\"char_offset\":%u}",
                   (i > 0 ? "," : ""),
                   (int)s->x_sp, (int)s->y_sp, (int)s->width_sp, (int)s->height_sp,
                   (unsigned)s->special_type, (unsigned long long)s->src_tag,
                   (unsigned)TEXEDITOR_TAG_FILE_ID(s->src_tag),
                   (unsigned)TEXEDITOR_TAG_MACRO_OFF(s->src_tag),
                   (unsigned)TEXEDITOR_TAG_CHAR_OFF(s->src_tag));
    }
    texeditor_serialize_fonts_json(f, dl, 0);
    fprintf(f, "],\"cells\":[");
    for (size_t i = 0; i < dl->cell_count; i++) {
        const texeditor_align_cell_t *c = &dl->cells[i];
        fprintf(f, "%s{\"group_id\":%u,\"align_id\":%u,\"file_id\":%u,\"cmd_offset\":%u,"
                   "\"x_sp\":%d,\"y_sp\":%d,\"width_sp\":%d,\"height_sp\":%d,\"depth_sp\":%d}",
                   (i > 0 ? "," : ""),
                   (unsigned)c->group_id, (unsigned)c->align_id, (unsigned)c->file_id, (unsigned)c->cmd_offset,
                   (int)c->x_sp, (int)c->y_sp, (int)c->width_sp, (int)c->height_sp, (int)c->depth_sp);
    }
    fprintf(f, "]}");
}

int texeditor_dump_display_list_json(const char *filename)
{
    FILE *f = fopen(filename, "w");
    if (!f) return -1;
    texeditor_dl_catch_up(&texeditor_current_dl);
    texeditor_serialize_display_list_json(f, &texeditor_current_dl);
    fclose(f);
    return 0;
}

int texeditor_dump_display_list_binary(const char *filename)
{
    FILE *f = fopen(filename, "wb");
    if (!f) return -1;
    texeditor_dl_catch_up(&texeditor_current_dl);
    const texeditor_display_list_t *dl = &texeditor_current_dl;

    uint32_t header[8];
    header[0] = 0x54455844; /* 'TEXD' */
    header[1] = (uint32_t)dl->page_num;
    header[2] = (uint32_t)dl->page_width_sp;
    header[3] = (uint32_t)dl->page_height_sp;
    header[4] = (uint32_t)dl->glyph_count;
    header[5] = (uint32_t)dl->rule_count;
    header[6] = (uint32_t)dl->special_count;
    header[7] = 0; /* padding */

    fwrite(header, sizeof(uint32_t), 8, f);
    if (dl->glyph_count > 0) {
        fwrite(dl->glyphs, sizeof(texeditor_display_glyph_t), dl->glyph_count, f);
    }
    if (dl->rule_count > 0) {
        fwrite(dl->rules, sizeof(texeditor_display_rule_t), dl->rule_count, f);
    }
    if (dl->special_count > 0) {
        fwrite(dl->specials, sizeof(texeditor_display_special_t), dl->special_count, f);
    }

    fclose(f);
    return 0;
}

/*
 * Called on engine finish to output Milestone 4 Report to stderr if enabled
 */
void texeditor_dl_on_finish(void)
{
    if (iniversion) return;
    if (!texeditor_is_dl_enabled()) {
        texeditor_src_tag_free();
        return;
    }
    const char *rep = getenv("TEXEDITOR_DISPLAY_LIST");
    if (!rep || *rep == '\0' || *rep == '0') {
        texeditor_src_tag_free();
        return;
    }

    fprintf(stderr, "\n====================================================================================================\n");
    fprintf(stderr, " TeXEditor Milestone 4 Report — Display-List Extraction & Source Sync\n");
    fprintf(stderr, "====================================================================================================\n");
    fprintf(stderr, " Page | Glyphs | Rules | Specials | Extract (us) | Status\n");
    fprintf(stderr, "------+--------+-------+----------+--------------+-------------------------------------------------\n");

    for (int i = 0; i < texeditor_dl_page_stat_count; i++) {
        const texeditor_dl_page_stat_t *st = &texeditor_dl_page_stats[i];
        fprintf(stderr, " %4d | %6zu | %5zu | %8zu | %10.1f us | %s (target <= 200 us)\n",
                st->page_num, st->glyph_count, st->rule_count, st->special_count,
                st->extract_us,
                st->extract_us <= 200.0 ? "PASS" : "WARN");
    }
    fprintf(stderr, "====================================================================================================\n\n");
    texeditor_src_tag_free();
}
