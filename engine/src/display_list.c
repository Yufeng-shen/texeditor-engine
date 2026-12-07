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

    if (src->math_ast_count > dst->math_ast_cap) {
        dst->math_ast_cap = src->math_ast_count + 32;
        dst->math_ast = (texeditor_math_ast_node_t *)realloc(dst->math_ast, dst->math_ast_cap * sizeof(texeditor_math_ast_node_t));
    }
    dst->math_ast_count = src->math_ast_count;
    if (src->math_ast_count > 0 && dst->math_ast) {
        memcpy(dst->math_ast, src->math_ast, src->math_ast_count * sizeof(texeditor_math_ast_node_t));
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
 * ===========================================================================
 * Hierarchical Semantic Math AST Builder (dl->math_ast)
 * ===========================================================================
 */

static uint32_t texeditor_dl_add_math_ast(texeditor_display_list_t *dl,
                                          uint32_t parent_id, uint32_t group_id,
                                          uint16_t file_id, uint8_t role, uint8_t is_slot,
                                          uint32_t cmd_off, uint32_t start_off, uint32_t end_off)
{
    if (dl->math_ast_count >= dl->math_ast_cap) {
        size_t new_cap = dl->math_ast_cap == 0 ? 64 : dl->math_ast_cap * 2;
        dl->math_ast = (texeditor_math_ast_node_t *)realloc(dl->math_ast, new_cap * sizeof(texeditor_math_ast_node_t));
        dl->math_ast_cap = new_cap;
    }
    uint32_t nid = (uint32_t)(dl->math_ast_count + 1);
    texeditor_math_ast_node_t *n = &dl->math_ast[dl->math_ast_count++];
    memset(n, 0, sizeof(*n));
    n->node_id = nid;
    n->parent_id = parent_id;
    n->group_id = group_id;
    n->file_id = file_id;
    n->role = role;
    n->is_slot = is_slot;
    n->cmd_offset = cmd_off;
    n->start_offset = start_off;
    n->end_offset = end_off;
    return nid;
}

static int texeditor_ast_is_alpha(unsigned char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

static int texeditor_ast_is_unescaped(const char *src, size_t idx)
{
    size_t bs = 0;
    while (idx > 0 && src[idx - 1] == '\\') {
        bs++;
        idx--;
    }
    return (bs % 2) == 0;
}

static size_t texeditor_ast_skip_ws(const char *src, size_t pos, size_t end)
{
    while (pos < end) {
        char c = src[pos];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            pos++;
            continue;
        }
        if (c == '%') {
            while (pos < end && src[pos] != '\n') pos++;
            continue;
        }
        break;
    }
    return pos;
}

/*
 * Parse a TeX argument starting at pos (after optional whitespace):
 *   {...} -> balanced brace group ([open+1, close])
 *   \cmd  -> control sequence ([pos, cmd_end])
 *   x     -> single character ([pos, pos+1])
 */
static int texeditor_ast_parse_arg(const char *src, size_t end, size_t pos,
                                   uint32_t *out_cmd_off, uint32_t *out_start,
                                   uint32_t *out_end, size_t *out_next_pos)
{
    pos = texeditor_ast_skip_ws(src, pos, end);
    if (pos >= end) return 0;

    if (src[pos] == '{') {
        size_t open_pos = pos;
        int depth = 1;
        size_t p = open_pos + 1;
        while (p < end && depth > 0) {
            if (src[p] == '%' && texeditor_ast_is_unescaped(src, p)) {
                while (p < end && src[p] != '\n') p++;
                continue;
            }
            if (src[p] == '\\' && p + 1 < end && !texeditor_ast_is_alpha((unsigned char)src[p + 1])) {
                p += 2;
                continue;
            }
            if (src[p] == '{') depth++;
            else if (src[p] == '}') {
                depth--;
                if (depth == 0) {
                    *out_cmd_off = (uint32_t)open_pos;
                    *out_start = (uint32_t)(open_pos + 1);
                    *out_end = (uint32_t)p;
                    *out_next_pos = p + 1;
                    return 1;
                }
            }
            p++;
        }
        *out_cmd_off = (uint32_t)open_pos;
        *out_start = (uint32_t)(open_pos + 1);
        *out_end = (uint32_t)end;
        *out_next_pos = end;
        return 1;
    }

    if (src[pos] == '\\') {
        size_t cs = pos + 1;
        if (cs < end && texeditor_ast_is_alpha((unsigned char)src[cs])) {
            while (cs < end && texeditor_ast_is_alpha((unsigned char)src[cs])) cs++;
        } else if (cs < end) {
            cs++;
        }
        *out_cmd_off = (uint32_t)pos;
        *out_start = (uint32_t)pos;
        *out_end = (uint32_t)cs;
        *out_next_pos = cs;
        return 1;
    }

    *out_cmd_off = (uint32_t)pos;
    *out_start = (uint32_t)pos;
    *out_end = (uint32_t)(pos + 1);
    *out_next_pos = pos + 1;
    return 1;
}

static int texeditor_ast_match_cmd(const char *cmd, size_t clen, const char *lit)
{
    return strlen(lit) == clen && strncmp(cmd, lit, clen) == 0;
}

static int texeditor_ast_is_frac_cmd(const char *cmd, size_t clen)
{
    return texeditor_ast_match_cmd(cmd, clen, "frac") ||
           texeditor_ast_match_cmd(cmd, clen, "dfrac") ||
           texeditor_ast_match_cmd(cmd, clen, "tfrac") ||
           texeditor_ast_match_cmd(cmd, clen, "cfrac") ||
           texeditor_ast_match_cmd(cmd, clen, "binom") ||
           texeditor_ast_match_cmd(cmd, clen, "dbinom") ||
           texeditor_ast_match_cmd(cmd, clen, "tbinom");
}

static int texeditor_ast_is_big_op_cmd(const char *cmd, size_t clen)
{
    static const char *const ops[] = {
        "int", "oint", "iint", "iiint", "iiiint", "idotsint",
        "sum", "prod", "coprod",
        "bigcup", "bigcap", "bigsqcup", "bigvee", "bigwedge",
        "bigoplus", "bigotimes", "bigodot", "biguplus",
        "lim", "limsup", "liminf", "sup", "inf", "max", "min", "det", "Pr"
    };
    for (size_t i = 0; i < sizeof(ops) / sizeof(ops[0]); i++) {
        if (texeditor_ast_match_cmd(cmd, clen, ops[i])) return 1;
    }
    return 0;
}

static int texeditor_ast_is_math_env(const char *name, size_t len)
{
    static const char *const envs[] = {
        "equation", "equation*", "align", "align*", "alignat", "alignat*",
        "gather", "gather*", "multline", "multline*", "flalign", "flalign*",
        "eqnarray", "eqnarray*", "math", "displaymath"
    };
    for (size_t i = 0; i < sizeof(envs) / sizeof(envs[0]); i++) {
        if (strlen(envs[i]) == len && strncmp(name, envs[i], len) == 0) return 1;
    }
    return 0;
}

static int texeditor_ast_parse_env_cmd(const char *src, size_t src_len, size_t pos,
                                       const char *kw, char *out_name, size_t max_name, size_t *out_end)
{
    size_t klen = strlen(kw);
    if (pos + klen + 2 >= src_len || strncmp(src + pos, kw, klen) != 0) return 0;
    size_t p = texeditor_ast_skip_ws(src, pos + klen, src_len);
    if (p >= src_len || src[p] != '{') return 0;
    p++;
    size_t n = 0;
    while (p < src_len && src[p] != '}' && src[p] != '\n' && n + 1 < max_name) {
        out_name[n++] = src[p++];
    }
    if (p >= src_len || src[p] != '}') return 0;
    out_name[n] = '\0';
    *out_end = p + 1;
    return texeditor_ast_is_math_env(out_name, n);
}

/*
 * Locate the enclosing math formula span [out_start, out_end] containing seed_off.
 */
static int texeditor_ast_find_math_span(const char *src, size_t src_len, uint32_t seed_off,
                                        uint32_t *out_start, uint32_t *out_end)
{
    if (!src || seed_off >= src_len) return 0;

    /* Walk backward up to 4096 bytes stopping at a blank line (paragraph boundary) */
    size_t para_start = (size_t)seed_off;
    size_t limit_back = (seed_off > 4096) ? (size_t)(seed_off - 4096) : 0;
    while (para_start > limit_back) {
        if (src[para_start - 1] == '\n') {
            size_t k = para_start - 1;
            while (k > limit_back && (src[k - 1] == ' ' || src[k - 1] == '\t' || src[k - 1] == '\r')) k--;
            if (k > limit_back && src[k - 1] == '\n') {
                break;
            }
        }
        para_start--;
    }

    size_t scan_end = (size_t)seed_off + 4096;
    if (scan_end > src_len) scan_end = src_len;

    enum { M_NONE = 0, M_DOLLAR, M_DDOLLAR, M_PAREN, M_BRACK, M_ENV } mode = M_NONE;
    char cur_env[64] = {0};
    size_t span_open_delim = 0;
    size_t span_start = 0;

    size_t p = para_start;
    while (p < scan_end) {
        if (mode != M_NONE && p > (size_t)seed_off && src[p] == '\n') {
            size_t k = p + 1;
            while (k < scan_end && (src[k] == ' ' || src[k] == '\t' || src[k] == '\r')) k++;
            if (k < scan_end && src[k] == '\n') break;
        }
        if (src[p] == '%' && texeditor_ast_is_unescaped(src, p)) {
            while (p < scan_end && src[p] != '\n') p++;
            continue;
        }
        if (src[p] == '\\') {
            if (p + 1 < scan_end && (src[p + 1] == '$' || src[p + 1] == '%' ||
                src[p + 1] == '{' || src[p + 1] == '}' || src[p + 1] == '_' || src[p + 1] == '\\')) {
                p += 2;
                continue;
            }
            if (mode == M_NONE) {
                char env_buf[64];
                size_t env_end = 0;
                if (texeditor_ast_parse_env_cmd(src, scan_end, p, "\\begin", env_buf, sizeof(env_buf), &env_end)) {
                    mode = M_ENV;
                    strncpy(cur_env, env_buf, sizeof(cur_env) - 1);
                    cur_env[sizeof(cur_env) - 1] = '\0';
                    span_open_delim = p;
                    span_start = env_end;
                    p = env_end;
                    continue;
                }
                if (p + 1 < scan_end && src[p + 1] == '[') {
                    mode = M_BRACK;
                    span_open_delim = p;
                    span_start = p + 2;
                    p += 2;
                    continue;
                }
                if (p + 1 < scan_end && src[p + 1] == '(') {
                    mode = M_PAREN;
                    span_open_delim = p;
                    span_start = p + 2;
                    p += 2;
                    continue;
                }
            } else if (mode == M_ENV) {
                char env_buf[64];
                size_t env_end = 0;
                if (texeditor_ast_parse_env_cmd(src, scan_end, p, "\\end", env_buf, sizeof(env_buf), &env_end) &&
                    strcmp(env_buf, cur_env) == 0) {
                    if ((size_t)seed_off >= span_open_delim && (size_t)seed_off <= env_end) {
                        *out_start = (uint32_t)span_start;
                        *out_end = (uint32_t)p;
                        return 1;
                    }
                    mode = M_NONE;
                    p = env_end;
                    if (p > (size_t)seed_off) break;
                    continue;
                }
            } else if (mode == M_BRACK && p + 1 < scan_end && src[p + 1] == ']') {
                if ((size_t)seed_off >= span_open_delim && (size_t)seed_off <= p + 2) {
                    *out_start = (uint32_t)span_start;
                    *out_end = (uint32_t)p;
                    return 1;
                }
                mode = M_NONE;
                p += 2;
                if (p > (size_t)seed_off) break;
                continue;
            } else if (mode == M_PAREN && p + 1 < scan_end && src[p + 1] == ')') {
                if ((size_t)seed_off >= span_open_delim && (size_t)seed_off <= p + 2) {
                    *out_start = (uint32_t)span_start;
                    *out_end = (uint32_t)p;
                    return 1;
                }
                mode = M_NONE;
                p += 2;
                if (p > (size_t)seed_off) break;
                continue;
            }
            p++;
            continue;
        }

        if (src[p] == '$' && texeditor_ast_is_unescaped(src, p)) {
            int is_double = (p + 1 < scan_end && src[p + 1] == '$');
            if (mode == M_NONE) {
                mode = is_double ? M_DDOLLAR : M_DOLLAR;
                span_open_delim = p;
                span_start = p + (is_double ? 2 : 1);
                p = span_start;
                continue;
            } else if ((mode == M_DDOLLAR && is_double) || (mode == M_DOLLAR && !is_double)) {
                size_t close_end = p + (is_double ? 2 : 1);
                if ((size_t)seed_off >= span_open_delim && (size_t)seed_off <= close_end) {
                    *out_start = (uint32_t)span_start;
                    *out_end = (uint32_t)p;
                    return 1;
                }
                mode = M_NONE;
                p = close_end;
                if (p > (size_t)seed_off) break;
                continue;
            }
        }
        p++;
    }

    if (mode != M_NONE && (size_t)seed_off >= span_open_delim) {
        *out_start = (uint32_t)span_start;
        *out_end = (uint32_t)p;
        return 1;
    }
    return 0;
}

typedef struct {
    uint16_t fid;
    uint32_t start;
    uint32_t end;
} texeditor_ast_span_t;

typedef struct {
    uint32_t left_cmd_off;
    uint32_t body_start;
} texeditor_ast_delim_frame_t;

static void texeditor_ast_scan_formula(texeditor_display_list_t *dl, uint16_t fid,
                                       const char *src, uint32_t f_start, uint32_t f_end)
{
    uint32_t consumed_scripts[256];
    int consumed_count = 0;
    texeditor_ast_delim_frame_t delim_stack[32];
    int delim_sp = 0;

    size_t p = f_start;
    while (p < (size_t)f_end) {
        char c = src[p];
        if (c == '%') {
            while (p < (size_t)f_end && src[p] != '\n') p++;
            continue;
        }
        if (c == '\\') {
            if (p + 1 >= (size_t)f_end) break;
            if (!texeditor_ast_is_alpha((unsigned char)src[p + 1])) {
                p += 2;
                continue;
            }
            size_t cmd_off = p;
            size_t cs = p + 1;
            while (cs < (size_t)f_end && texeditor_ast_is_alpha((unsigned char)src[cs])) cs++;
            const char *cmd = src + p + 1;
            size_t clen = cs - (p + 1);

            if (texeditor_ast_is_frac_cmd(cmd, clen)) {
                uint32_t cmd1 = 0, s1 = 0, e1 = 0, cmd2 = 0, s2 = 0, e2 = 0;
                size_t next1 = cs, next2 = cs;
                if (texeditor_ast_parse_arg(src, f_end, cs, &cmd1, &s1, &e1, &next1) &&
                    texeditor_ast_parse_arg(src, f_end, next1, &cmd2, &s2, &e2, &next2)) {
                    uint32_t gid = 0;
                    for (size_t ri = 0; ri < dl->rule_count; ri++) {
                        const texeditor_display_rule_t *r = &dl->rules[ri];
                        if (r->role == TEXEDITOR_ROLE_BAR &&
                            TEXEDITOR_TAG_FILE_ID(r->src_tag) == fid &&
                            TEXEDITOR_TAG_MACRO_OFF(r->src_tag) == (uint32_t)cmd_off) {
                            gid = r->group_id;
                            break;
                        }
                    }
                    uint32_t bar_id = texeditor_dl_add_math_ast(dl, 0, gid, fid, TEXEDITOR_ROLE_BAR, 0,
                                                                (uint32_t)cmd_off, (uint32_t)cmd_off, (uint32_t)next2);
                    texeditor_dl_add_math_ast(dl, bar_id, gid, fid, TEXEDITOR_ROLE_NUM, 1, cmd1, s1, e1);
                    texeditor_dl_add_math_ast(dl, bar_id, gid, fid, TEXEDITOR_ROLE_DEN, 1, cmd2, s2, e2);
                }
                p = cs;
                continue;
            }

            if (texeditor_ast_match_cmd(cmd, clen, "sqrt")) {
                size_t pos = texeditor_ast_skip_ws(src, cs, f_end);
                if (pos < (size_t)f_end && src[pos] == '[') {
                    size_t opt_open = pos;
                    size_t q = opt_open + 1;
                    int bdepth = 0;
                    while (q < (size_t)f_end) {
                        if (src[q] == '\\' && q + 1 < (size_t)f_end) { q += 2; continue; }
                        if (src[q] == '{') bdepth++;
                        else if (src[q] == '}' && bdepth > 0) bdepth--;
                        else if (src[q] == ']' && bdepth == 0) break;
                        q++;
                    }
                    if (q < (size_t)f_end && src[q] == ']') {
                        texeditor_dl_add_math_ast(dl, 0, 0, fid, TEXEDITOR_ROLE_RADICAL, 1,
                                                  (uint32_t)opt_open, (uint32_t)(opt_open + 1), (uint32_t)q);
                        pos = q + 1;
                    }
                }
                uint32_t rcmd = 0, rs = 0, re = 0;
                size_t rnext = pos;
                if (texeditor_ast_parse_arg(src, f_end, pos, &rcmd, &rs, &re, &rnext)) {
                    uint32_t gid = 0;
                    for (size_t gi = 0; gi < dl->glyph_count; gi++) {
                        const texeditor_display_glyph_t *g = &dl->glyphs[gi];
                        if (g->role == TEXEDITOR_ROLE_RADICAL &&
                            TEXEDITOR_TAG_FILE_ID(g->src_tag) == fid &&
                            TEXEDITOR_TAG_MACRO_OFF(g->src_tag) == (uint32_t)cmd_off) {
                            gid = g->group_id;
                            break;
                        }
                    }
                    texeditor_dl_add_math_ast(dl, 0, gid, fid, TEXEDITOR_ROLE_RADICAL, 1,
                                              (uint32_t)cmd_off, rs, re);
                }
                p = cs;
                continue;
            }

            if (texeditor_ast_match_cmd(cmd, clen, "left")) {
                size_t q = texeditor_ast_skip_ws(src, cs, f_end);
                if (q < (size_t)f_end) {
                    if (src[q] == '\\' && q + 1 < (size_t)f_end) {
                        q++;
                        if (texeditor_ast_is_alpha((unsigned char)src[q])) {
                            while (q < (size_t)f_end && texeditor_ast_is_alpha((unsigned char)src[q])) q++;
                        } else {
                            q++;
                        }
                    } else {
                        q++;
                    }
                }
                if (delim_sp < 32) {
                    delim_stack[delim_sp].left_cmd_off = (uint32_t)cmd_off;
                    delim_stack[delim_sp].body_start = (uint32_t)q;
                    delim_sp++;
                }
                p = q;
                continue;
            }

            if (texeditor_ast_match_cmd(cmd, clen, "right")) {
                if (delim_sp > 0) {
                    delim_sp--;
                    texeditor_dl_add_math_ast(dl, 0, 0, fid, TEXEDITOR_ROLE_DELIM, 0,
                                              delim_stack[delim_sp].left_cmd_off,
                                              delim_stack[delim_sp].body_start,
                                              (uint32_t)cmd_off);
                }
                p = cs;
                continue;
            }

            if (texeditor_ast_is_big_op_cmd(cmd, clen)) {
                size_t scan = cs;
                int has_sub = 0, has_sup = 0;
                uint32_t sub_cmd = 0, sub_s = 0, sub_e = 0;
                uint32_t sup_cmd = 0, sup_s = 0, sup_e = 0;
                size_t op_end = cs;

                for (int pass = 0; pass < 3; pass++) {
                    scan = texeditor_ast_skip_ws(src, scan, f_end);
                    if (scan + 7 <= (size_t)f_end && strncmp(src + scan, "\\limits", 7) == 0 &&
                        (scan + 7 == (size_t)f_end || !texeditor_ast_is_alpha((unsigned char)src[scan + 7]))) {
                        scan += 7;
                        op_end = scan;
                        continue;
                    }
                    if (scan + 9 <= (size_t)f_end && strncmp(src + scan, "\\nolimits", 9) == 0 &&
                        (scan + 9 == (size_t)f_end || !texeditor_ast_is_alpha((unsigned char)src[scan + 9]))) {
                        scan += 9;
                        op_end = scan;
                        continue;
                    }
                    if (scan < (size_t)f_end && src[scan] == '_' && !has_sub) {
                        uint32_t acmd = 0;
                        size_t nextp = scan + 1;
                        if (texeditor_ast_parse_arg(src, f_end, scan + 1, &acmd, &sub_s, &sub_e, &nextp)) {
                            has_sub = 1;
                            sub_cmd = (uint32_t)scan;
                            if (consumed_count < 256) consumed_scripts[consumed_count++] = sub_cmd;
                            scan = nextp;
                            op_end = nextp;
                            continue;
                        }
                    }
                    if (scan < (size_t)f_end && src[scan] == '^' && !has_sup) {
                        uint32_t acmd = 0;
                        size_t nextp = scan + 1;
                        if (texeditor_ast_parse_arg(src, f_end, scan + 1, &acmd, &sup_s, &sup_e, &nextp)) {
                            has_sup = 1;
                            sup_cmd = (uint32_t)scan;
                            if (consumed_count < 256) consumed_scripts[consumed_count++] = sup_cmd;
                            scan = nextp;
                            op_end = nextp;
                            continue;
                        }
                    }
                    break;
                }

                uint32_t op_id = texeditor_dl_add_math_ast(dl, 0, 0, fid, TEXEDITOR_ROLE_OP, 0,
                                                           (uint32_t)cmd_off, (uint32_t)cmd_off, (uint32_t)op_end);
                if (has_sub) {
                    texeditor_dl_add_math_ast(dl, op_id, 0, fid, TEXEDITOR_ROLE_LIMIT_LO, 1, sub_cmd, sub_s, sub_e);
                }
                if (has_sup) {
                    texeditor_dl_add_math_ast(dl, op_id, 0, fid, TEXEDITOR_ROLE_LIMIT_UP, 1, sup_cmd, sup_s, sup_e);
                }
                p = cs;
                continue;
            }

            p = cs;
            continue;
        }

        if (c == '_' || c == '^') {
            int already = 0;
            for (int i = 0; i < consumed_count; i++) {
                if (consumed_scripts[i] == (uint32_t)p) {
                    already = 1;
                    break;
                }
            }
            if (!already) {
                uint32_t acmd = 0, as = 0, ae = 0;
                size_t anext = p + 1;
                if (texeditor_ast_parse_arg(src, f_end, p + 1, &acmd, &as, &ae, &anext)) {
                    uint8_t role = (c == '^') ? TEXEDITOR_ROLE_SUP : TEXEDITOR_ROLE_SUB;
                    texeditor_dl_add_math_ast(dl, 0, 0, fid, role, 1, (uint32_t)p, as, ae);
                }
            }
        }
        p++;
    }
}

static void texeditor_dl_build_math_ast(texeditor_display_list_t *dl)
{
    if (!dl) return;
    dl->math_ast_count = 0;

    int has_math = 0;
    for (size_t i = 0; i < dl->glyph_count; i++) {
        if (dl->glyphs[i].role > 0) { has_math = 1; break; }
    }
    if (!has_math) {
        for (size_t i = 0; i < dl->rule_count; i++) {
            if (dl->rules[i].role > 0) { has_math = 1; break; }
        }
    }
    if (!has_math) return;

    texeditor_ast_span_t spans[64];
    int span_count = 0;

    for (size_t pass = 0; pass < 2; pass++) {
        size_t count = (pass == 0) ? dl->glyph_count : dl->rule_count;
        for (size_t i = 0; i < count; i++) {
            uint64_t tag = (pass == 0) ? dl->glyphs[i].src_tag : dl->rules[i].src_tag;
            uint8_t role = (pass == 0) ? dl->glyphs[i].role : dl->rules[i].role;
            if (role == 0 || tag == 0) continue;

            uint16_t fid = TEXEDITOR_TAG_FILE_ID(tag);
            uint32_t coff = TEXEDITOR_TAG_CHAR_OFF(tag);
            uint32_t moff = TEXEDITOR_TAG_MACRO_OFF(tag);
            uint32_t seed = (coff > 0) ? coff : moff;
            if (fid == 0 || seed == 0 || fid > (uint16_t)texeditor_vfs_file_count || !texeditor_vfs_files[fid - 1].in_use) {
                continue;
            }

            int dup = 0;
            for (int si = 0; si < span_count; si++) {
                if (spans[si].fid == fid && seed >= spans[si].start && seed <= spans[si].end) {
                    dup = 1;
                    break;
                }
            }
            if (dup || span_count >= 64) continue;

            const char *src = (const char *)texeditor_vfs_files[fid - 1].data;
            size_t src_len = texeditor_vfs_files[fid - 1].len;
            uint32_t fs = 0, fe = 0;
            if (texeditor_ast_find_math_span(src, src_len, seed, &fs, &fe) && fe > fs) {
                int dup2 = 0;
                for (int si = 0; si < span_count; si++) {
                    if (spans[si].fid == fid && spans[si].start == fs && spans[si].end == fe) {
                        dup2 = 1;
                        break;
                    }
                }
                if (!dup2) {
                    spans[span_count].fid = fid;
                    spans[span_count].start = fs;
                    spans[span_count].end = fe;
                    span_count++;
                }
            }
        }
    }

    for (int si = 0; si < span_count; si++) {
        uint16_t fid = spans[si].fid;
        const char *src = (const char *)texeditor_vfs_files[fid - 1].data;
        texeditor_ast_scan_formula(dl, fid, src, spans[si].start, spans[si].end);
    }

    if (dl->math_ast_count == 0) return;

    /* 1. Resolve hierarchical parent_id by innermost enclosing source span */
    for (size_t i = 0; i < dl->math_ast_count; i++) {
        if (dl->math_ast[i].parent_id != 0) continue;
        const texeditor_math_ast_node_t *ci = &dl->math_ast[i];
        uint32_t ci_outer = (ci->end_offset >= ci->cmd_offset) ? (ci->end_offset - ci->cmd_offset) : 0;
        uint32_t best_parent = 0;
        uint32_t best_span = 0xFFFFFFFFU;

        for (size_t j = 0; j < dl->math_ast_count; j++) {
            if (i == j) continue;
            const texeditor_math_ast_node_t *cj = &dl->math_ast[j];
            if (cj->file_id != ci->file_id) continue;
            if (cj->start_offset <= ci->cmd_offset && ci->end_offset <= cj->end_offset) {
                uint32_t cj_outer = (cj->end_offset >= cj->cmd_offset) ? (cj->end_offset - cj->cmd_offset) : 0;
                int strictly_outer = (cj_outer > ci_outer) ||
                                     (cj_outer == ci_outer && cj->node_id < ci->node_id);
                if (strictly_outer && cj_outer < best_span) {
                    best_span = cj_outer;
                    best_parent = cj->node_id;
                }
            }
        }
        dl->math_ast[i].parent_id = best_parent;
    }

    /* 2. Populate bounding boxes & group_ids from extracted page glyphs/rules */
    for (size_t i = 0; i < dl->math_ast_count; i++) {
        texeditor_math_ast_node_t *n = &dl->math_ast[i];
        int32_t min_x = 0x7FFFFFFF, max_x = -0x7FFFFFFF;
        int32_t min_top = 0x7FFFFFFF, max_bot = -0x7FFFFFFF;
        int has_box = 0;

        for (size_t gi = 0; gi < dl->glyph_count; gi++) {
            const texeditor_display_glyph_t *g = &dl->glyphs[gi];
            if (g->role == 0 || TEXEDITOR_TAG_FILE_ID(g->src_tag) != n->file_id) continue;
            uint32_t coff = TEXEDITOR_TAG_CHAR_OFF(g->src_tag);
            uint32_t moff = TEXEDITOR_TAG_MACRO_OFF(g->src_tag);
            uint32_t ioff = (coff > 0) ? coff : moff;
            int match = (ioff >= n->start_offset && ioff < n->end_offset) ||
                        (n->role == TEXEDITOR_ROLE_OP && g->role == TEXEDITOR_ROLE_OP && moff == n->cmd_offset) ||
                        (n->role == TEXEDITOR_ROLE_RADICAL && g->role == TEXEDITOR_ROLE_RADICAL && moff == n->cmd_offset);
            if (!match) continue;
            if (n->group_id == 0 && g->group_id > 0 && g->role == n->role) {
                n->group_id = g->group_id;
            }
            int32_t x0 = g->x_sp, x1 = g->x_sp + g->width_sp;
            int32_t y0 = g->y_sp - g->height_sp, y1 = g->y_sp + g->depth_sp;
            if (!has_box || x0 < min_x) min_x = x0;
            if (!has_box || x1 > max_x) max_x = x1;
            if (!has_box || y0 < min_top) min_top = y0;
            if (!has_box || y1 > max_bot) max_bot = y1;
            has_box = 1;
        }

        for (size_t ri = 0; ri < dl->rule_count; ri++) {
            const texeditor_display_rule_t *r = &dl->rules[ri];
            if (r->role == 0 || TEXEDITOR_TAG_FILE_ID(r->src_tag) != n->file_id) continue;
            uint32_t coff = TEXEDITOR_TAG_CHAR_OFF(r->src_tag);
            uint32_t moff = TEXEDITOR_TAG_MACRO_OFF(r->src_tag);
            uint32_t ioff = (coff > 0) ? coff : moff;
            int match = (ioff >= n->start_offset && ioff < n->end_offset) ||
                        (n->role == TEXEDITOR_ROLE_BAR && r->role == TEXEDITOR_ROLE_BAR && moff == n->cmd_offset) ||
                        (n->role == TEXEDITOR_ROLE_RADICAL && r->role == TEXEDITOR_ROLE_RADICAL && moff == n->cmd_offset);
            if (!match) continue;
            if (n->group_id == 0 && r->group_id > 0 && r->role == n->role) {
                n->group_id = r->group_id;
            }
            int32_t x0 = r->x_sp, x1 = r->x_sp + r->width_sp;
            int32_t y0 = r->y_sp - r->height_sp, y1 = r->y_sp;
            if (!has_box || x0 < min_x) min_x = x0;
            if (!has_box || x1 > max_x) max_x = x1;
            if (!has_box || y0 < min_top) min_top = y0;
            if (!has_box || y1 > max_bot) max_bot = y1;
            has_box = 1;
        }

        if (has_box) {
            n->x_sp = min_x;
            n->y_sp = max_bot;
            n->width_sp = max_x - min_x;
            n->height_sp = max_bot - min_top;
            n->depth_sp = 0;
        } else if (n->is_slot) {
            /* Synthesize bounding box for empty brace slots like \frac{}{b} or x^{} */
            int placed = 0;
            const int32_t slot_w = 262144;
            const int32_t slot_h = 393216;
            if ((n->role == TEXEDITOR_ROLE_NUM || n->role == TEXEDITOR_ROLE_DEN) && n->parent_id > 0) {
                const texeditor_math_ast_node_t *bar_node = NULL;
                for (size_t j = 0; j < dl->math_ast_count; j++) {
                    if (dl->math_ast[j].node_id == n->parent_id) {
                        bar_node = &dl->math_ast[j];
                        break;
                    }
                }
                const texeditor_display_rule_t *bar_rule = NULL;
                if (bar_node) {
                    for (size_t ri = 0; ri < dl->rule_count; ri++) {
                        const texeditor_display_rule_t *r = &dl->rules[ri];
                        if (r->role == TEXEDITOR_ROLE_BAR &&
                            TEXEDITOR_TAG_FILE_ID(r->src_tag) == n->file_id &&
                            TEXEDITOR_TAG_MACRO_OFF(r->src_tag) == bar_node->cmd_offset) {
                            bar_rule = r;
                            break;
                        }
                    }
                }
                if (bar_rule) {
                    n->x_sp = bar_rule->x_sp + (bar_rule->width_sp > slot_w ? (bar_rule->width_sp - slot_w) / 2 : 0);
                    n->width_sp = slot_w;
                    n->height_sp = slot_h;
                    n->depth_sp = 0;
                    if (n->role == TEXEDITOR_ROLE_NUM) {
                        n->y_sp = (bar_rule->y_sp - bar_rule->height_sp) - 65536;
                    } else {
                        n->y_sp = bar_rule->y_sp + 65536 + slot_h;
                    }
                    placed = 1;
                }
            }
            if (!placed) {
                const texeditor_display_glyph_t *anchor = NULL;
                uint32_t best_off = 0;
                for (size_t gi = 0; gi < dl->glyph_count; gi++) {
                    const texeditor_display_glyph_t *g = &dl->glyphs[gi];
                    if (TEXEDITOR_TAG_FILE_ID(g->src_tag) != n->file_id) continue;
                    uint32_t coff = TEXEDITOR_TAG_CHAR_OFF(g->src_tag);
                    uint32_t moff = TEXEDITOR_TAG_MACRO_OFF(g->src_tag);
                    uint32_t ioff = (coff > 0) ? coff : moff;
                    if (ioff > 0 && ioff <= n->cmd_offset && ioff >= best_off) {
                        best_off = ioff;
                        anchor = g;
                    }
                }
                if (anchor) {
                    n->x_sp = anchor->x_sp + anchor->width_sp;
                    n->width_sp = slot_w;
                    n->depth_sp = 0;
                    if (n->role == TEXEDITOR_ROLE_SUP || n->role == TEXEDITOR_ROLE_LIMIT_UP) {
                        n->height_sp = 327680;
                        n->y_sp = (anchor->y_sp - anchor->height_sp) + 262144;
                    } else if (n->role == TEXEDITOR_ROLE_SUB || n->role == TEXEDITOR_ROLE_LIMIT_LO) {
                        n->height_sp = 327680;
                        n->y_sp = anchor->y_sp + 196608;
                    } else {
                        n->height_sp = (anchor->height_sp > 0) ? anchor->height_sp : slot_h;
                        n->y_sp = anchor->y_sp;
                    }
                }
            }
        }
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
    dl->math_ast_count = 0;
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
    texeditor_dl_build_math_ast(dl);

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

    /* Cache display list for multi-page random access & IPC queries */
    if (dl->page_num >= 1 && dl->page_num < TEXEDITOR_MAX_CACHED_PAGES) {
        texeditor_dl_copy(&texeditor_page_cache[dl->page_num], dl);
        texeditor_page_cache_valid[dl->page_num] = 1;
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
        texeditor_dl_catch_up(&texeditor_page_cache[page_num]);
        return &texeditor_page_cache[page_num];
    }
    return NULL;
}

int texeditor_get_total_pages(void)
{
    int max_p = 1;
    for (int p = 1; p < TEXEDITOR_MAX_CACHED_PAGES; p++) {
        if (texeditor_page_cache_valid[p]) {
            max_p = p;
        }
    }
    return max_p;
}

void texeditor_invalidate_cached_pages_after(int last_valid_page)
{
    for (int p = last_valid_page + 1; p < TEXEDITOR_MAX_CACHED_PAGES; p++) {
        texeditor_page_cache_valid[p] = 0;
    }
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
    for (size_t i = 0; i < dl->math_ast_count; i++) {
        texeditor_math_ast_node_t *n = &dl->math_ast[i];
        if (n->file_id != file_id) continue;
        n->cmd_offset = texeditor_shift_u32_offset(n->cmd_offset, edit_offset, delete_len, insert_len, 0xFFFFFFFFU);
        n->start_offset = texeditor_shift_u32_offset(n->start_offset, edit_offset, delete_len, insert_len, 0xFFFFFFFFU);
        n->end_offset = texeditor_shift_u32_offset(n->end_offset, edit_offset, delete_len, insert_len, 0xFFFFFFFFU);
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
        }
    }
    texeditor_dl_edit_log_len = 0;
    texeditor_current_dl.applied_edit_seq = 0;
    for (int p = 0; p < TEXEDITOR_MAX_CACHED_PAGES; p++) {
        texeditor_page_cache[p].applied_edit_seq = 0;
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
    fprintf(f, "  \"math_ast_count\": %zu,\n", dl->math_ast_count);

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
    fprintf(f, "  ],\n  \"math_ast\": [\n");
    for (size_t i = 0; i < dl->math_ast_count; i++) {
        const texeditor_math_ast_node_t *n = &dl->math_ast[i];
        fprintf(f, "    {\"node_id\": %u, \"parent_id\": %u, \"group_id\": %u, \"file_id\": %u, "
                   "\"role\": %u, \"is_slot\": %u, \"cmd_offset\": %u, \"start_offset\": %u, \"end_offset\": %u, "
                   "\"x_sp\": %d, \"y_sp\": %d, \"width_sp\": %d, \"height_sp\": %d, \"depth_sp\": %d}%s\n",
                   (unsigned)n->node_id, (unsigned)n->parent_id, (unsigned)n->group_id, (unsigned)n->file_id,
                   (unsigned)n->role, (unsigned)n->is_slot,
                   (unsigned)n->cmd_offset, (unsigned)n->start_offset, (unsigned)n->end_offset,
                   (int)n->x_sp, (int)n->y_sp, (int)n->width_sp, (int)n->height_sp, (int)n->depth_sp,
                   (i + 1 < dl->math_ast_count) ? "," : "");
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
               "\"glyph_count\":%zu,\"rule_count\":%zu,\"special_count\":%zu,\"math_ast_count\":%zu,\"glyphs\":[",
            dl->page_num, (int)dl->page_width_sp, (int)dl->page_height_sp, dl->extract_us,
            dl->glyph_count, dl->rule_count, dl->special_count, dl->math_ast_count);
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
    fprintf(f, "],\"math_ast\":[");
    for (size_t i = 0; i < dl->math_ast_count; i++) {
        const texeditor_math_ast_node_t *n = &dl->math_ast[i];
        fprintf(f, "%s{\"node_id\":%u,\"parent_id\":%u,\"group_id\":%u,\"file_id\":%u,"
                   "\"role\":%u,\"is_slot\":%u,\"cmd_offset\":%u,\"start_offset\":%u,\"end_offset\":%u,"
                   "\"x_sp\":%d,\"y_sp\":%d,\"width_sp\":%d,\"height_sp\":%d,\"depth_sp\":%d}",
                   (i > 0 ? "," : ""),
                   (unsigned)n->node_id, (unsigned)n->parent_id, (unsigned)n->group_id, (unsigned)n->file_id,
                   (unsigned)n->role, (unsigned)n->is_slot,
                   (unsigned)n->cmd_offset, (unsigned)n->start_offset, (unsigned)n->end_offset,
                   (int)n->x_sp, (int)n->y_sp, (int)n->width_sp, (int)n->height_sp, (int)n->depth_sp);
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
