/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 Yufeng Shen */
/*
 * pdf_incremental.c — Virtual in-memory PDF stream (mem_pdf),
 * per-page/per-font delta capture, Single Merged %%EOF incremental assembler,
 * and structural/PGF divergence detection for TeXEditor.
 *
 * Compiled as part of texeditor_engine.c inside utils.c.
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "texeditor_platform.h"
#include "pdf_incremental.h"
#include "arena_cow.h"
#include "vfs_aux.h"

/* Declared in pdftexd.h / pdftexcoerce.h (already included by utils.c) */
extern int texeditor_is_worker_enabled(void);
extern int texeditor_worker_is_started(void);
extern void texeditorfinishpdfproc(void);
extern void ttf_free(void);
extern char *fb_array;
extern char *fb_ptr;

#define TEXEDITOR_PDF_DELTA_INLINE_MAX (256 * 1024)
#define TEXEDITOR_MAX_PGF_RES_BUF 4096

/* ============================================================================
 * Growable Byte Buffer & Object Offset Table
 * ============================================================================ */

typedef struct {
    uint8_t *data;
    size_t len;
    size_t cap;
    size_t cursor;
} texeditor_byte_buf_t;

typedef struct {
    int obj_id;
    size_t rel_offset;
} texeditor_delta_obj_rec_t;

typedef struct {
    int active;
    texeditor_byte_buf_t buf;
    texeditor_delta_obj_rec_t *objs;
    size_t obj_count;
    size_t obj_cap;
    int max_obj_id;
} texeditor_delta_slot_t;

/* ============================================================================
 * Module State
 * ============================================================================ */

static int g_pdf_mode_cached = -1;
static int g_pdf_sentinel_marker = 0;

/* Modes: 0 = mem_pdf, 1 = delta_stage (page), 2 = delta_font_stage */
static int g_delta_mode = 0;
static int g_suppress_delta_font_trees = 0;
static int g_pdf_discard_mode = 0;

static texeditor_byte_buf_t g_mem_pdf = {NULL, 0, 0, 0};

static texeditor_delta_slot_t g_delta_stage = {0};
static texeditor_delta_slot_t g_delta_font_stage = {0};
static texeditor_delta_slot_t g_delta_pages[TEXEDITOR_MAX_CHECKPOINTS];
static texeditor_delta_slot_t *g_delta_fonts = NULL;
static int g_delta_fonts_cap = 0;

static texeditor_byte_buf_t g_merged_delta_buf = {NULL, 0, 0, 0};

/* Base PDF Metadata & Checksums */
static int g_has_base_pdf = 0;
static int g_pdf_rev = 0;
static size_t g_base_len = 0;
static size_t g_base_startxref = 0;
static int g_base_root_obj = 0;
static int g_base_info_obj = 0;
static int g_base_max_obj_id = 0;
static int g_base_total_pages = 0;
static char g_base_trailer_id[256] = {0};
static char g_base_pdf_path[512] = {0};

static integer g_base_page_obj_id[TEXEDITOR_MAX_CHECKPOINTS];
static integer g_base_page_parent_id[TEXEDITOR_MAX_CHECKPOINTS];

/* Canonical Font Baselines for Font Deltas */
static integer *g_base_pdf_font_num = NULL;
static charusedarray *g_base_pdf_char_used = NULL;
static int g_base_fonts_cap = 0;
static int g_base_max_font_ptr = 0;

/* Last-page structural scalar baseline (for final page where C_{N+1} does not exist) */
static integer g_base_last_destnamesptr = 0;
static integer g_base_last_firstoutline = 0;
static integer g_base_last_lastoutline = 0;
static integer g_base_last_parentoutline = 0;
static halfword g_base_last_catalogtoks = 0;
static integer g_base_last_catalogopenaction = 0;
static halfword g_base_last_namestoks = 0;
static halfword g_base_last_trailertoks = 0;
static integer g_base_last_head_thread = 0;

/* PGF reserved global resource lists snapshot from base.pdf */
static char g_base_pgf_extgs[TEXEDITOR_MAX_PGF_RES_BUF] = {0};
static char g_base_pgf_patterns[TEXEDITOR_MAX_PGF_RES_BUF] = {0};
static char g_base_pgf_colorspaces[TEXEDITOR_MAX_PGF_RES_BUF] = {0};

/* Per-edit router outcome flags */
static int g_last_edit_needs_c0 = 0;
static int g_last_edit_page_count_mismatch = 0;

/* Atomic temp file tracking & cleanup */
static char g_delta_temp_paths[8][512];
static int g_delta_temp_count = 0;
static int g_atexit_registered = 0;

/* ============================================================================
 * Buffer Helpers
 * ============================================================================ */

static void buf_ensure_cap(texeditor_byte_buf_t *b, size_t needed)
{
    if (needed <= b->cap) return;
    size_t new_cap = (b->cap == 0) ? (512 * 1024) : b->cap;
    while (new_cap < needed) {
        new_cap *= 2;
    }
    uint8_t *p = (uint8_t *)realloc(b->data, new_cap);
    if (!p) {
        fprintf(stderr, "[PDF-INC] FATAL: OOM growing buffer to %zu bytes\n", new_cap);
        _exit(1);
    }
    if (new_cap > b->cap) {
        memset(p + b->cap, 0, new_cap - b->cap);
    }
    b->data = p;
    b->cap = new_cap;
}

static void buf_write_at_cursor(texeditor_byte_buf_t *b, const void *ptr, size_t len)
{
    if (len == 0 || !ptr) return;
    size_t end_pos = b->cursor + len;
    buf_ensure_cap(b, end_pos);
    memcpy(b->data + b->cursor, ptr, len);
    b->cursor = end_pos;
    if (b->cursor > b->len) {
        b->len = b->cursor;
    }
}

static void buf_write_stream_length_at(texeditor_byte_buf_t *b, longinteger length, longinteger offset)
{
    if (offset < 0 || (size_t)offset >= b->len) return;
    char tmp[64];
    int n = snprintf(tmp, sizeof(tmp), "%" LONGINTEGER_PRI "i", (LONGINTEGER_TYPE)length);
    if (n <= 0) return;
    size_t wlen = (size_t)n;
    if ((size_t)offset + wlen > b->len) {
        buf_ensure_cap(b, (size_t)offset + wlen);
        b->len = (size_t)offset + wlen;
    }
    memcpy(b->data + offset, tmp, wlen);
}

static void delta_slot_clear(texeditor_delta_slot_t *s)
{
    s->active = 0;
    s->buf.len = 0;
    s->buf.cursor = 0;
    s->obj_count = 0;
    s->max_obj_id = 0;
}

static void delta_slot_free(texeditor_delta_slot_t *s)
{
    free(s->buf.data);
    free(s->objs);
    memset(s, 0, sizeof(*s));
}

static void delta_slot_copy(texeditor_delta_slot_t *dst, const texeditor_delta_slot_t *src)
{
    delta_slot_clear(dst);
    if (src->buf.len > 0) {
        buf_ensure_cap(&dst->buf, src->buf.len);
        memcpy(dst->buf.data, src->buf.data, src->buf.len);
    }
    dst->buf.len = src->buf.len;
    dst->buf.cursor = src->buf.cursor;
    if (src->obj_count > 0) {
        if (dst->obj_cap < src->obj_count) {
            size_t nc = src->obj_count * 2;
            if (nc < 32) nc = 32;
            dst->objs = (texeditor_delta_obj_rec_t *)realloc(
                dst->objs, nc * sizeof(texeditor_delta_obj_rec_t));
            dst->obj_cap = nc;
        }
        memcpy(dst->objs, src->objs, src->obj_count * sizeof(texeditor_delta_obj_rec_t));
    }
    dst->obj_count = src->obj_count;
    dst->max_obj_id = src->max_obj_id;
    dst->active = 1;
}

static void delta_slot_record_obj(texeditor_delta_slot_t *s, int obj_id, size_t rel_offset)
{
    if (obj_id <= 0) return;
    for (size_t i = 0; i < s->obj_count; i++) {
        if (s->objs[i].obj_id == obj_id) {
            s->objs[i].rel_offset = rel_offset;
            return;
        }
    }
    if (s->obj_count >= s->obj_cap) {
        size_t nc = (s->obj_cap == 0) ? 32 : s->obj_cap * 2;
        s->objs = (texeditor_delta_obj_rec_t *)realloc(
            s->objs, nc * sizeof(texeditor_delta_obj_rec_t));
        s->obj_cap = nc;
    }
    s->objs[s->obj_count].obj_id = obj_id;
    s->objs[s->obj_count].rel_offset = rel_offset;
    s->obj_count++;
    if (obj_id > s->max_obj_id) {
        s->max_obj_id = obj_id;
    }
}

static texeditor_byte_buf_t *active_write_buf(void)
{
    if (g_delta_mode == 1) return &g_delta_stage.buf;
    if (g_delta_mode == 2) return &g_delta_font_stage.buf;
    return &g_mem_pdf;
}

/* ============================================================================
 * Mode & Temp File Hygiene
 * ============================================================================ */

static void texeditor_pdf_atexit_handler(void)
{
    texeditor_pdf_cleanup_temp_files();
}

static void ensure_atexit_registered(void)
{
    if (!g_atexit_registered) {
        atexit(texeditor_pdf_atexit_handler);
        g_atexit_registered = 1;
    }
}

void texeditor_pdf_cleanup_temp_files(void)
{
    if (g_base_pdf_path[0] != '\0') {
        if (strncmp(g_base_pdf_path, "mem://", 6) != 0) {
            texeditor_unlink(g_base_pdf_path);
        }
        g_base_pdf_path[0] = '\0';
    }
    for (int i = 0; i < g_delta_temp_count; i++) {
        if (g_delta_temp_paths[i][0] != '\0') {
            texeditor_unlink(g_delta_temp_paths[i]);
            g_delta_temp_paths[i][0] = '\0';
        }
    }
    g_delta_temp_count = 0;
}

int texeditor_is_pdf_mode(void)
{
    if (g_pdf_mode_cached < 0) {
        if (!texeditor_is_worker_enabled()) {
            g_pdf_mode_cached = 0;
        } else {
            const char *env = getenv("TEXEDITOR_PDF_MODE");
            g_pdf_mode_cached = (env && env[0] != '\0' && strcmp(env, "0") != 0) ? 1 : 0;
        }
    }
    return g_pdf_mode_cached;
}

int texeditorispdfmode(void)
{
    return texeditor_is_pdf_mode();
}

int texeditor_pdf_in_delta_mode(void)
{
    return (texeditor_is_pdf_mode() && g_delta_mode != 0) ? 1 : 0;
}

int texeditorpdfindeltamode(void)
{
    return texeditor_pdf_in_delta_mode();
}

int texeditor_pdf_should_intercept(void)
{
    return (!iniversion && texeditor_is_pdf_mode()) ? 1 : 0;
}

FILE *texeditor_pdf_get_sentinel(void)
{
    return (FILE *)&g_pdf_sentinel_marker;
}

int texeditor_pdf_is_stream_intercepted(FILE *stream)
{
    if (!texeditor_pdf_should_intercept()) return 0;
    if (stream == texeditor_pdf_get_sentinel() || stream == pdffile) return 1;
    return 0;
}

void texeditor_pdf_on_ensure_open(void)
{
    pdffile = texeditor_pdf_get_sentinel();
}

void texeditorpdfonensureopen(void)
{
    texeditor_pdf_on_ensure_open();
}

void texeditor_pdf_on_remove_file(void)
{
    if (!texeditor_pdf_should_intercept()) return;
    texeditor_byte_buf_t *b = active_write_buf();
    b->len = 0;
    b->cursor = 0;
}

/* ============================================================================
 * PDF Stream I/O Interception
 * ============================================================================ */

void texeditor_pdf_set_discard_mode(int enabled)
{
    g_pdf_discard_mode = enabled ? 1 : 0;
}

size_t texeditor_pdf_write(const void *ptr, size_t len)
{
    if (g_pdf_discard_mode && g_delta_mode == 0) {
        return len;
    }
    texeditor_byte_buf_t *b = active_write_buf();
    buf_write_at_cursor(b, ptr, len);
    return len;
}

void texeditor_pdf_write_stream_length(longinteger length, longinteger offset)
{
    if (g_pdf_discard_mode && g_delta_mode == 0) {
        return;
    }
    texeditor_byte_buf_t *b = active_write_buf();
    buf_write_stream_length_at(b, length, offset);
}

void texeditor_pdf_record_obj(integer obj_id, longinteger rel_offset)
{
    if (!texeditor_pdf_should_intercept() || g_pdf_discard_mode) return;
    if (g_delta_mode == 1) {
        delta_slot_record_obj(&g_delta_stage, (int)obj_id, (size_t)rel_offset);
    } else if (g_delta_mode == 2) {
        delta_slot_record_obj(&g_delta_font_stage, (int)obj_id, (size_t)rel_offset);
    }
}

void texeditorpdfrecordobj(integer obj_id, longinteger rel_offset)
{
    texeditor_pdf_record_obj(obj_id, rel_offset);
}

/* ============================================================================
 * Page Object & Parent Pinning (Handles P mod 6 == 1 cleanly)
 * ============================================================================ */

integer texeditor_pdf_get_page_obj_id(integer page_num)
{
    if (page_num >= 1 && page_num < TEXEDITOR_MAX_CHECKPOINTS) {
        return g_base_page_obj_id[page_num];
    }
    return 0;
}

integer texeditorpdfgetpageobjid(integer page_num)
{
    return texeditor_pdf_get_page_obj_id(page_num);
}

void texeditor_pdf_set_page_obj_id(integer page_num, integer obj_id)
{
    if (!texeditor_pdf_should_intercept() || g_delta_mode != 0 || g_pdf_discard_mode) return;
    if (page_num >= 1 && page_num < TEXEDITOR_MAX_CHECKPOINTS) {
        g_base_page_obj_id[page_num] = obj_id;
    }
}

void texeditorpdfsetpageobjid(integer page_num, integer obj_id)
{
    texeditor_pdf_set_page_obj_id(page_num, obj_id);
}

integer texeditor_pdf_get_page_parent_id(integer page_num)
{
    if (page_num >= 1 && page_num < TEXEDITOR_MAX_CHECKPOINTS) {
        return g_base_page_parent_id[page_num];
    }
    return 0;
}

integer texeditorpdfgetpageparentid(integer page_num)
{
    return texeditor_pdf_get_page_parent_id(page_num);
}

void texeditor_pdf_set_page_parent_id(integer page_num, integer parent_obj_id)
{
    if (!texeditor_pdf_should_intercept() || g_delta_mode != 0 || g_pdf_discard_mode) return;
    if (page_num >= 1 && page_num < TEXEDITOR_MAX_CHECKPOINTS) {
        g_base_page_parent_id[page_num] = parent_obj_id;
    }
}

void texeditorpdfsetpageparentid(integer page_num, integer parent_obj_id)
{
    texeditor_pdf_set_page_parent_id(page_num, parent_obj_id);
}

/* ============================================================================
 * Read-Only TeX Hash Lookup & PGF Resource Inspection
 * ============================================================================ */

static halfword pdf_readonly_find_cs(const char *name)
{
    size_t len = strlen(name);
    if (len == 0 || !hash || !strstart || !strpool || !zeqtb) return 0;
    integer h = (uint8_t)name[0];
    for (size_t k = 1; k < len; k++) {
        h = h + h + (uint8_t)name[k];
        while (h >= 8501) h -= 8501;
    }
    halfword p = (halfword)(h + 514);
    for (;;) {
        if (hash[p].v.RH > 0) {
            strnumber s = hash[p].v.RH;
            if ((size_t)(strstart[s + 1] - strstart[s]) == len) {
                poolpointer sp = strstart[s];
                int match = 1;
                for (size_t k = 0; k < len; k++) {
                    if ((uint8_t)strpool[sp + k] != (uint8_t)name[k]) {
                        match = 0;
                        break;
                    }
                }
                if (match) return p;
            }
        }
        if (hash[p].v.LH == 0) return 0;
        p = hash[p].v.LH;
    }
}

static void pdf_readonly_serialize_macro(const char *cs_name, char *out, size_t max_len)
{
    out[0] = '\0';
    halfword cs = pdf_readonly_find_cs(cs_name);
    if (cs == 0) return;
    /* Macro command codes in pdftex are call..long_outer_call (111..114) */
    uint8_t cmd = zeqtb[cs].hh.b0;
    if (cmd < 111 || cmd > 114) return;
    halfword p = zeqtb[cs].hh.v.RH;
    if (p <= memmin || p >= memmax) return;
    p = zmem[p].hh.v.RH; /* skip reference count head */
    size_t pos = 0;
    int guard = 0;
    while (p != TEXEDITOR_NULL && p > memmin && p < memmax && guard++ < 8192) {
        halfword tok = zmem[p].hh.v.LH;
        if (tok < 4096) {
            /* Character token: low 8 bits are char code */
            uint8_t ch = (uint8_t)(tok & 0xff);
            if (pos + 1 < max_len) out[pos++] = (char)ch;
        } else {
            /* CS token marker */
            int w = snprintf(out + pos, max_len - pos, "\x01%u;", (unsigned)tok);
            if (w > 0 && pos + (size_t)w < max_len) pos += (size_t)w;
        }
        p = zmem[p].hh.v.RH;
    }
    out[pos] = '\0';
}

/* Returns 1 if `cur` is empty or matches / extends cleanly inside `base` (i.e. NO unseen entries) */
static int pgf_resource_list_is_subset(const char *base_str, const char *cur_str)
{
    if (cur_str[0] == '\0') return 1;
    if (strcmp(base_str, cur_str) == 0) return 1;
    /* In PGF (`pgfsys-pdftex.def`), entries accumulate at front/back separated by `/` or space.
     * Check every `/pgf@...` segment of cur_str exists in base_str. */
    const char *p = cur_str;
    while (*p) {
        const char *slash = strstr(p, "/pgf");
        if (!slash) break;
        const char *end = slash + 4;
        /* Advance until the closing `>>` or next `/pgf` */
        const char *close = strstr(end, ">>");
        if (close) {
            end = close + 2;
        } else {
            const char *next_slash = strstr(end, "/pgf");
            end = next_slash ? next_slash : (end + strlen(end));
        }
        size_t seg_len = (size_t)(end - slash);
        if (seg_len == 0 || seg_len >= TEXEDITOR_MAX_PGF_RES_BUF) return 0;
        char seg[TEXEDITOR_MAX_PGF_RES_BUF];
        memcpy(seg, slash, seg_len);
        seg[seg_len] = '\0';
        if (strstr(base_str, seg) == NULL) {
            return 0; /* Unseen PGF global resource -> needs rebuild! */
        }
        p = end;
    }
    return 1;
}

static void capture_pgf_resource_baseline(void)
{
    pdf_readonly_serialize_macro("pgf@sys@pgf@resource@list@extgs",
                                 g_base_pgf_extgs, sizeof(g_base_pgf_extgs));
    pdf_readonly_serialize_macro("pgf@sys@pgf@resource@list@patterns",
                                 g_base_pgf_patterns, sizeof(g_base_pgf_patterns));
    pdf_readonly_serialize_macro("pgf@sys@pgf@resource@list@colorspaces",
                                 g_base_pgf_colorspaces, sizeof(g_base_pgf_colorspaces));
}

/* ============================================================================
 * Trailer Parser & Atomic File Writer for base.pdf
 * ============================================================================ */

static void parse_trailer_metadata(const uint8_t *buf, size_t len, size_t startxref_off)
{
    g_base_info_obj = 0;
    g_base_trailer_id[0] = '\0';
    if (!buf || len == 0 || startxref_off >= len) return;

    size_t tail_len = len - startxref_off;
    if (tail_len > 4096) tail_len = 4096;
    char *tail = (char *)malloc(tail_len + 1);
    if (!tail) return;
    memcpy(tail, buf + (len - tail_len), tail_len);
    tail[tail_len] = '\0';

    const char *info_kw = strstr(tail, "/Info ");
    if (info_kw) {
        g_base_info_obj = atoi(info_kw + 6);
    }
    const char *id_kw = strstr(tail, "/ID ");
    if (!id_kw) id_kw = strstr(tail, "/ID[");
    if (id_kw) {
        const char *lb = strchr(id_kw, '[');
        const char *rb = lb ? strchr(lb, ']') : NULL;
        if (lb && rb && (size_t)(rb - lb + 1) < sizeof(g_base_trailer_id)) {
            size_t idlen = (size_t)(rb - lb + 1);
            memcpy(g_base_trailer_id, lb, idlen);
            g_base_trailer_id[idlen] = '\0';
        }
    }
    free(tail);
}

void texeditor_pdf_reset_all_c_heaps_and_trees(void)
{
    texeditor_reset_pdf_font_trees();
    texeditor_reset_pdf_encodings();
    texeditor_reset_subset_tags();
    texeditor_reset_epdf_objs();
    texeditor_reset_png_state();
    ttf_free();
    if (fb_array) fb_ptr = fb_array;
}

static void clear_all_deltas(void)
{
    for (int p = 0; p < TEXEDITOR_MAX_CHECKPOINTS; p++) {
        delta_slot_clear(&g_delta_pages[p]);
    }
    for (int f = 0; f < g_delta_fonts_cap; f++) {
        delta_slot_clear(&g_delta_fonts[f]);
    }
    delta_slot_clear(&g_delta_stage);
    delta_slot_clear(&g_delta_font_stage);
}

void texeditor_pdf_prepare_full_rebuild(void)
{
    g_delta_mode = 0;
    g_mem_pdf.len = 0;
    g_mem_pdf.cursor = 0;
    clear_all_deltas();
    memset(g_base_page_obj_id, 0, sizeof(g_base_page_obj_id));
    memset(g_base_page_parent_id, 0, sizeof(g_base_page_parent_id));
    texeditor_pdf_reset_all_c_heaps_and_trees();
    texeditor_reset_writezip();
    texeditor_reset_png_state();
}

void texeditor_pdf_rewind_to(size_t pdf_gone_pos)
{
    g_delta_mode = 0;
    clear_all_deltas();
    if (pdf_gone_pos > g_mem_pdf.len) {
        pdf_gone_pos = g_mem_pdf.len;
    }
    g_mem_pdf.len = pdf_gone_pos;
    g_mem_pdf.cursor = pdf_gone_pos;
    texeditor_pdf_reset_all_c_heaps_and_trees();
    texeditor_reset_writezip();
    texeditor_reset_png_state();
}

size_t texeditor_pdf_get_mem_len(void)
{
    return g_mem_pdf.len;
}

void texeditor_after_finish_pdf(integer root_obj, longinteger startxref_off, integer max_sys_obj)
{
    if (!texeditor_pdf_should_intercept()) return;
    if (totalpages <= 0 || g_mem_pdf.len == 0) {
        g_has_base_pdf = 0;
        return;
    }

    ensure_atexit_registered();
    g_pdf_rev++;
    g_has_base_pdf = 1;
    g_base_len = g_mem_pdf.len;
    g_base_startxref = (size_t)startxref_off;
    g_base_root_obj = (int)root_obj;
    g_base_max_obj_id = (int)max_sys_obj;
    g_base_total_pages = (int)totalpages;

    parse_trailer_metadata(g_mem_pdf.data, g_mem_pdf.len, g_base_startxref);
    clear_all_deltas();

    /* Snapshot per-font object IDs and character bitmaps used in base.pdf */
    int fmax_need = (int)fontmax + 16;
    if (fmax_need < (int)fontptr + 16) fmax_need = (int)fontptr + 16;
    if (fmax_need > g_base_fonts_cap) {
        g_base_pdf_font_num = (integer *)realloc(
            g_base_pdf_font_num, (size_t)fmax_need * sizeof(integer));
        g_base_pdf_char_used = (charusedarray *)realloc(
            g_base_pdf_char_used, (size_t)fmax_need * sizeof(charusedarray));
        g_delta_fonts = (texeditor_delta_slot_t *)realloc(
            g_delta_fonts, (size_t)fmax_need * sizeof(texeditor_delta_slot_t));
        for (int i = g_delta_fonts_cap; i < fmax_need; i++) {
            memset(&g_delta_fonts[i], 0, sizeof(texeditor_delta_slot_t));
        }
        g_base_fonts_cap = fmax_need;
        g_delta_fonts_cap = fmax_need;
    }
    memset(g_base_pdf_font_num, 0, (size_t)g_base_fonts_cap * sizeof(integer));
    memset(g_base_pdf_char_used, 0, (size_t)g_base_fonts_cap * sizeof(charusedarray));
    g_base_max_font_ptr = (int)fontptr;
    for (int f = 1; f <= (int)fontptr && f < g_base_fonts_cap; f++) {
        g_base_pdf_font_num[f] = pdffontnum ? pdffontnum[f] : 0;
        if (pdfcharused) {
            memcpy(g_base_pdf_char_used[f], pdfcharused[f], sizeof(charusedarray));
        }
    }

    /* Snapshot last-page outline/dest/catalog/thread scalars + PGF global resource baseline */
    g_base_last_destnamesptr = pdfdestnamesptr;
    g_base_last_firstoutline = pdffirstoutline;
    g_base_last_lastoutline = pdflastoutline;
    g_base_last_parentoutline = pdfparentoutline;
    g_base_last_catalogtoks = pdfcatalogtoks;
    g_base_last_catalogopenaction = pdfcatalogopenaction;
    g_base_last_namestoks = pdfnamestoks;
    g_base_last_trailertoks = pdftrailertoks;
    g_base_last_head_thread = headtab[10]; /* obj_type_thread */
    capture_pgf_resource_baseline();

    /* Persist base.pdf atomically in temp dir (or virtual mem:// on WASM) and remove previous rev file */
    char old_path[512];
    snprintf(old_path, sizeof(old_path), "%s", g_base_pdf_path);
#if TEXEDITOR_OS_WASM
    snprintf(g_base_pdf_path, sizeof(g_base_pdf_path), "mem://base_%d.pdf", g_pdf_rev);
#else
    char tmp_dir[384];
    texeditor_get_temp_dir(tmp_dir, sizeof(tmp_dir));
    for (char *p = tmp_dir; *p; p++) {
        if (*p == '\\') *p = '/';
    }
    snprintf(g_base_pdf_path, sizeof(g_base_pdf_path),
             "%s/texeditor_pdf_%d_%d.pdf", tmp_dir, texeditor_getpid(), g_pdf_rev);
    if (texeditor_atomic_write_file(g_base_pdf_path, g_mem_pdf.data, g_mem_pdf.len) != 0) {
        g_base_pdf_path[0] = '\0';
    }
    if (old_path[0] != '\0' && strcmp(old_path, g_base_pdf_path) != 0 && strncmp(old_path, "mem://", 6) != 0) {
        texeditor_unlink(old_path);
    }
#endif

    /* Reset libc font/encoding/subset/epdf C structures so subsequent CoW rollbacks
     * start clean without stale pointers or duplicate encoding objects. */
    texeditor_pdf_reset_all_c_heaps_and_trees();
}

void texeditorafterfinishpdf(integer root_obj, longinteger startxref_off, integer max_sys_obj)
{
    texeditor_after_finish_pdf(root_obj, startxref_off, max_sys_obj);
}

int texeditor_pdf_has_base(void) { return g_has_base_pdf; }
const char *texeditor_pdf_get_base_path(void) { return g_base_pdf_path; }
size_t texeditor_pdf_get_base_len(void) { return g_base_len; }
int texeditor_pdf_get_rev(void) { return g_pdf_rev; }
int texeditor_pdf_get_base_total_pages(void) { return g_base_total_pages; }

int texeditor_pdf_get_lowest_active_delta_page(void)
{
    int min_p = 0;
    for (int p = 1; p < TEXEDITOR_MAX_CHECKPOINTS; p++) {
        if (g_delta_pages[p].active) {
            if (min_p == 0 || p < min_p) min_p = p;
        }
    }
    return min_p;
}

void texeditor_pdf_emit_base_ready_event(int invalidate_from_page)
{
    if (!g_has_base_pdf || g_base_pdf_path[0] == '\0') return;
    if (invalidate_from_page < 1) invalidate_from_page = 1;
    printf("\n{\"event\":\"pdf_base_ready\",\"rev\":%d,\"path\":\"%s\",\"byte_length\":%zu,\"total_pages\":%d,\"invalidate_from_page\":%d}\n",
           g_pdf_rev, g_base_pdf_path, g_base_len, g_base_total_pages, invalidate_from_page);
    fflush(stdout);
}

/* ============================================================================
 * Phase 2: Delta Capture, Canonical Font Folding & Structural Divergence
 * ============================================================================ */

static int compute_max_active_obj_id_excluding(int exclude_page, int exclude_font)
{
    int m = g_base_max_obj_id;
    for (int p = 1; p < TEXEDITOR_MAX_CHECKPOINTS; p++) {
        if (p == exclude_page) continue;
        if (g_delta_pages[p].active && g_delta_pages[p].max_obj_id > m) {
            m = g_delta_pages[p].max_obj_id;
        }
    }
    for (int f = 1; f < g_delta_fonts_cap; f++) {
        if (f == exclude_font) continue;
        if (g_delta_fonts[f].active && g_delta_fonts[f].max_obj_id > m) {
            m = g_delta_fonts[f].max_obj_id;
        }
    }
    if (g_delta_mode != 0 && g_delta_stage.max_obj_id > m) {
        m = g_delta_stage.max_obj_id;
    }
    return m;
}

void texeditor_pdf_begin_page_delta(int rollback_page, int target_page)
{
    (void)rollback_page;
    g_last_edit_needs_c0 = 0;
    g_last_edit_page_count_mismatch = 0;
    if (!texeditor_is_pdf_mode() || !g_has_base_pdf) {
        g_delta_mode = 0;
        return;
    }

    delta_slot_clear(&g_delta_stage);
    g_delta_mode = 1;

    /* Reset pdfbuf & zlib before maincontrol() so every object emitted from Stomach
     * (\immediate\pdfobj/\pdfxform/\pdfximage) or Output Routine starts at offset 0. */
    pdfptr = 0;
    pdfgone = 0;
    zipwritestate = 0;
    texeditor_reset_writezip();
    texeditor_pdf_reset_all_c_heaps_and_trees();

    int bump = compute_max_active_obj_id_excluding(target_page, -1);
    if (sysobjptr < bump) sysobjptr = bump;
    if (objptr < sysobjptr) objptr = sysobjptr;
}

void texeditor_pdf_abort_current_delta(void)
{
    g_delta_mode = 0;
    delta_slot_clear(&g_delta_stage);
    delta_slot_clear(&g_delta_font_stage);
    texeditor_reset_writezip();
    zipwritestate = 0;
    pdfptr = 0;
    texeditor_pdf_reset_all_c_heaps_and_trees();
}

int texeditor_pdf_last_edit_needs_c0_rebuild(void) { return g_last_edit_needs_c0; }
int texeditor_pdf_last_edit_page_count_mismatch(void) { return g_last_edit_page_count_mismatch; }
void texeditor_pdf_mark_page_count_mismatch(void) { g_last_edit_page_count_mismatch = 1; }

void texeditor_pdf_reset_last_edit_flags(void)
{
    g_last_edit_needs_c0 = 0;
    g_last_edit_page_count_mismatch = 0;
}

static int detect_structural_divergence_for_page(int shipped_page)
{
    if (shipped_page > g_base_total_pages) {
        g_last_edit_page_count_mismatch = 1;
        return 1;
    }

    /* Compare against saved checkpoint C_{shipped_page + 1} (or base_last_* for final page). */
    const texeditor_checkpoint_t *next_cp = texeditor_get_cp(shipped_page + 1);
    if (shipped_page < g_base_total_pages &&
        next_cp != NULL &&
        next_cp->valid) {
        const texeditor_scalars_t *exp_s = &next_cp->scalars;
        if (pdfdestnamesptr != exp_s->pdfdestnamesptr ||
            pdffirstoutline != exp_s->pdffirstoutline ||
            pdflastoutline != exp_s->pdflastoutline ||
            pdfparentoutline != exp_s->pdfparentoutline ||
            pdfcatalogtoks != exp_s->pdfcatalogtoks ||
            pdfcatalogopenaction != exp_s->pdfcatalogopenaction ||
            pdfnamestoks != exp_s->pdfnamestoks ||
            pdftrailertoks != exp_s->pdftrailertoks ||
            headtab[10] != exp_s->headtab[10]) {
            g_last_edit_needs_c0 = 1;
        }
    } else if (shipped_page == g_base_total_pages) {
        if (pdfdestnamesptr != g_base_last_destnamesptr ||
            pdffirstoutline != g_base_last_firstoutline ||
            pdflastoutline != g_base_last_lastoutline ||
            pdfparentoutline != g_base_last_parentoutline ||
            pdfcatalogtoks != g_base_last_catalogtoks ||
            pdfcatalogopenaction != g_base_last_catalogopenaction ||
            pdfnamestoks != g_base_last_namestoks ||
            pdftrailertoks != g_base_last_trailertoks ||
            headtab[10] != g_base_last_head_thread) {
            g_last_edit_needs_c0 = 1;
        }
    }

    /* Check PGF global reserved resource lists for unseen ExtGState / Patterns / ColorSpaces */
    if (!g_last_edit_needs_c0) {
        char cur_buf[TEXEDITOR_MAX_PGF_RES_BUF];
        pdf_readonly_serialize_macro("pgf@sys@pgf@resource@list@extgs", cur_buf, sizeof(cur_buf));
        if (!pgf_resource_list_is_subset(g_base_pgf_extgs, cur_buf)) {
            g_last_edit_needs_c0 = 1;
        }
    }
    if (!g_last_edit_needs_c0) {
        char cur_buf[TEXEDITOR_MAX_PGF_RES_BUF];
        pdf_readonly_serialize_macro("pgf@sys@pgf@resource@list@patterns", cur_buf, sizeof(cur_buf));
        if (!pgf_resource_list_is_subset(g_base_pgf_patterns, cur_buf)) {
            g_last_edit_needs_c0 = 1;
        }
    }
    if (!g_last_edit_needs_c0) {
        char cur_buf[TEXEDITOR_MAX_PGF_RES_BUF];
        pdf_readonly_serialize_macro("pgf@sys@pgf@resource@list@colorspaces", cur_buf, sizeof(cur_buf));
        if (!pgf_resource_list_is_subset(g_base_pgf_colorspaces, cur_buf)) {
            g_last_edit_needs_c0 = 1;
        }
    }

    return 0;
}

int texeditor_pdf_on_shipout_delta_page(int shipped_page)
{
    if (!texeditor_is_pdf_mode() || g_delta_mode != 1) return 0;
    if (shipped_page < 1 || shipped_page >= TEXEDITOR_MAX_CHECKPOINTS) return -1;

    /* Flush any tail bytes from pdfbuf into g_delta_stage */
    pdfflush();

    /* Commit staged bytes/objects into delta_pages[shipped_page] */
    delta_slot_copy(&g_delta_pages[shipped_page], &g_delta_stage);
    detect_structural_divergence_for_page(shipped_page);

    /* Prepare staging buffer cleanly in case lookahead/ripple ships another page immediately */
    delta_slot_clear(&g_delta_stage);
    pdfptr = 0;
    pdfgone = 0;
    int bump = compute_max_active_obj_id_excluding(-1, -1);
    if (sysobjptr < bump) sysobjptr = bump;
    if (objptr < sysobjptr) objptr = sysobjptr;
    return 0;
}

static void append_font_delta_slot(int canonical_f, texeditor_delta_slot_t *target)
{
    /* Wait: dopdffont + writefontstuff appends into g_delta_font_stage, which we then
     * append onto target (shifted by target->buf.len!). */
    if (g_delta_font_stage.buf.len == 0) return;
    size_t old_len = target->buf.len;
    buf_ensure_cap(&target->buf, old_len + g_delta_font_stage.buf.len);
    memcpy(target->buf.data + old_len, g_delta_font_stage.buf.data, g_delta_font_stage.buf.len);
    target->buf.len = old_len + g_delta_font_stage.buf.len;
    target->buf.cursor = target->buf.len;
    for (size_t j = 0; j < g_delta_font_stage.obj_count; j++) {
        delta_slot_record_obj(target, g_delta_font_stage.objs[j].obj_id,
                              old_len + g_delta_font_stage.objs[j].rel_offset);
    }
    target->active = 1;
    (void)canonical_f;
}

static int font_has_any_charused(int f)
{
    if (!pdfcharused || f <= 0 || f > (int)fontptr) return 0;
    for (int b = 0; b < 32; b++) {
        if (pdfcharused[f][b] != 0) return 1;
    }
    return 0;
}

static int charused_has_unseen_bits(int f)
{
    if (!font_has_any_charused(f)) return 0;
    if (f > g_base_max_font_ptr || f >= g_base_fonts_cap) {
        return 1; /* Brand-new TFM loaded on this delta page */
    }
    if (g_base_pdf_font_num[f] <= 0) {
        return 1; /* Font was never emitted into base.pdf */
    }
    for (int b = 0; b < 32; b++) {
        if ((pdfcharused[f][b] & (uint8_t)(~g_base_pdf_char_used[f][b])) != 0) {
            return 1;
        }
    }
    return 0;
}

static void emit_single_font_to_slot(integer target_obj_id, internalfontnumber f,
                                     int target_page, int is_shared_canonical)
{
    delta_slot_clear(&g_delta_font_stage);
    g_delta_mode = 2;
    pdfptr = 0;
    pdfgone = 0;
    zipwritestate = 0;

    int exclude_f = is_shared_canonical ? (int)f : -1;
    int bump = compute_max_active_obj_id_excluding(-1, exclude_f);
    if (g_delta_pages[target_page].active && g_delta_pages[target_page].max_obj_id > bump) {
        bump = g_delta_pages[target_page].max_obj_id;
    }
    if (sysobjptr < bump) sysobjptr = bump;
    if (objptr < sysobjptr) objptr = sysobjptr;

    dopdffont(target_obj_id, f);
    writefontstuff();
    pdfflush();

    if (is_shared_canonical && (int)f < g_delta_fonts_cap) {
        delta_slot_copy(&g_delta_fonts[f], &g_delta_font_stage);
    } else if (target_page >= 1 && target_page < TEXEDITOR_MAX_CHECKPOINTS) {
        append_font_delta_slot((int)f, &g_delta_pages[target_page]);
    }
    delta_slot_clear(&g_delta_font_stage);
    texeditor_pdf_reset_all_c_heaps_and_trees();
}

void texeditor_pdf_finish_delta_and_emit_fonts(int target_page)
{
    if (!texeditor_is_pdf_mode() || !g_has_base_pdf) return;
    if (g_suppress_delta_font_trees) {
        g_delta_mode = 0;
        return;
    }

    int max_f = (int)fontptr;
    if (max_f <= 0) {
        g_delta_mode = 0;
        return;
    }

    /* 1. Fold all negative-linked child fonts (e.g. \large or microtype expansion)
     *    onto their canonical primary font i = -pdffontnum[k] in Arena memory. */
    if (pdffontnum && pdfcharused) {
        for (int k = 1; k <= max_f; k++) {
            if (fontused[k] && pdffontnum[k] < 0) {
                integer canon = -pdffontnum[k];
                if (canon >= 1 && canon <= max_f && pdffontnum[canon] > 0) {
                    for (int b = 0; b < 32; b++) {
                        pdfcharused[canon][b] |= pdfcharused[k][b];
                    }
                }
            }
        }
    }

    /* 2. Emit updated /Font + /FontDescriptor + /FontFile objects for any canonical font:
     *    - Branch A: pdffontnum[f] > g_base_max_obj_id -> freshly allocated obj ID on THIS
     *      delta page (must ALWAYS be defined inside delta_pages[target_page]!).
     *    - Branch B: pdffontnum[f] <= g_base_max_obj_id -> shared obj ID with base.pdf;
     *      emit into shared delta_fonts[f] whenever new glyph bits appeared (or never emitted). */
    for (int f = 1; f <= max_f; f++) {
        if (!pdffontnum || pdffontnum[f] <= 0) continue;
        if (!font_has_any_charused(f)) continue;

        if (pdffontnum[f] > g_base_max_obj_id) {
            /* Branch A: fresh font object ID allocated during delta pass */
            if (f <= g_base_max_font_ptr && f < g_base_fonts_cap) {
                for (int b = 0; b < 32; b++) {
                    pdfcharused[f][b] |= g_base_pdf_char_used[f][b];
                }
            }
            emit_single_font_to_slot(pdffontnum[f], (internalfontnumber)f, target_page, 0);
        } else if (charused_has_unseen_bits(f)) {
            /* Branch B: shared canonical font object ID from base.pdf */
            integer obj_id = pdffontnum[f];
            if (f <= g_base_max_font_ptr && f < g_base_fonts_cap) {
                if (g_base_pdf_font_num[f] > 0) obj_id = g_base_pdf_font_num[f];
                for (int b = 0; b < 32; b++) {
                    pdfcharused[f][b] |= g_base_pdf_char_used[f][b];
                }
                emit_single_font_to_slot(obj_id, (internalfontnumber)f, target_page, 1);
                g_base_pdf_font_num[f] = obj_id;
                memcpy(g_base_pdf_char_used[f], pdfcharused[f], sizeof(charusedarray));
            } else {
                emit_single_font_to_slot(obj_id, (internalfontnumber)f, target_page, 0);
            }
        }
    }

    /* 3. Flush any remaining pending fd_tree / fo_tree / fe_tree entries created directly
     *    by embedded vector PDFs (epdf_create_fontdescriptor() in pdftoepdf.cc)! */
    if (texeditor_has_pending_font_trees() || texeditor_has_pending_encodings()) {
        delta_slot_clear(&g_delta_font_stage);
        g_delta_mode = 2;
        pdfptr = 0;
        pdfgone = 0;
        zipwritestate = 0;
        int bump = compute_max_active_obj_id_excluding(-1, -1);
        if (sysobjptr < bump) sysobjptr = bump;
        if (objptr < sysobjptr) objptr = sysobjptr;

        writefontstuff();
        pdfflush();

        if (target_page >= 1 && target_page < TEXEDITOR_MAX_CHECKPOINTS) {
            append_font_delta_slot(0, &g_delta_pages[target_page]);
        }
        delta_slot_clear(&g_delta_font_stage);
        texeditor_pdf_reset_all_c_heaps_and_trees();
    }

    g_delta_mode = 0;
}

/* ============================================================================
 * Single Merged %%EOF Incremental Update Assembler
 * ============================================================================ */

static int cmp_delta_obj_rec(const void *a, const void *b)
{
    const texeditor_delta_obj_rec_t *oa = (const texeditor_delta_obj_rec_t *)a;
    const texeditor_delta_obj_rec_t *ob = (const texeditor_delta_obj_rec_t *)b;
    return (oa->obj_id < ob->obj_id) ? -1 : ((oa->obj_id > ob->obj_id) ? 1 : 0);
}

static void buf_append_str(texeditor_byte_buf_t *b, const char *s)
{
    buf_write_at_cursor(b, s, strlen(s));
}

int texeditor_pdf_assemble_merged_delta(const uint8_t **out_bytes, size_t *out_len)
{
    if (!g_has_base_pdf) return -1;

    g_merged_delta_buf.len = 0;
    g_merged_delta_buf.cursor = 0;

    size_t rec_cap = 256;
    size_t rec_cnt = 0;
    texeditor_delta_obj_rec_t *recs =
        (texeditor_delta_obj_rec_t *)malloc(rec_cap * sizeof(texeditor_delta_obj_rec_t));
    if (!recs) return -1;

    int max_obj = g_base_max_obj_id;

    /* Helper macro to collect a slot into g_merged_delta_buf */
    #define COLLECT_SLOT(slot_ptr) do { \
        const texeditor_delta_slot_t *sl = (slot_ptr); \
        if (sl->active && sl->buf.len > 0) { \
            size_t slot_abs_start = g_base_len + g_merged_delta_buf.len; \
            buf_write_at_cursor(&g_merged_delta_buf, sl->buf.data, sl->buf.len); \
            for (size_t j = 0; j < sl->obj_count; j++) { \
                int oid = sl->objs[j].obj_id; \
                size_t abs_off = slot_abs_start + sl->objs[j].rel_offset; \
                if (oid > max_obj) max_obj = oid; \
                int updated = 0; \
                for (size_t u = 0; u < rec_cnt; u++) { \
                    if (recs[u].obj_id == oid) { \
                        recs[u].rel_offset = abs_off; \
                        updated = 1; \
                        break; \
                    } \
                } \
                if (!updated) { \
                    if (rec_cnt >= rec_cap) { \
                        rec_cap *= 2; \
                        recs = (texeditor_delta_obj_rec_t *)realloc( \
                            recs, rec_cap * sizeof(texeditor_delta_obj_rec_t)); \
                    } \
                    recs[rec_cnt].obj_id = oid; \
                    recs[rec_cnt].rel_offset = abs_off; \
                    rec_cnt++; \
                } \
            } \
        } \
    } while (0)

    for (int p = 1; p < TEXEDITOR_MAX_CHECKPOINTS; p++) {
        if (g_delta_pages[p].active) {
            COLLECT_SLOT(&g_delta_pages[p]);
        }
    }
    for (int f = 1; f < g_delta_fonts_cap; f++) {
        if (g_delta_fonts[f].active) {
            COLLECT_SLOT(&g_delta_fonts[f]);
        }
    }
    #undef COLLECT_SLOT

    if (rec_cnt == 0 || g_merged_delta_buf.len == 0) {
        free(recs);
        if (out_bytes) *out_bytes = NULL;
        if (out_len) *out_len = 0;
        return 0;
    }

    qsort(recs, rec_cnt, sizeof(texeditor_delta_obj_rec_t), cmp_delta_obj_rec);

    /* Ensure object body ends with a newline before xref */
    if (g_merged_delta_buf.data[g_merged_delta_buf.len - 1] != '\n') {
        buf_append_str(&g_merged_delta_buf, "\n");
    }

    size_t xref_abs_off = g_base_len + g_merged_delta_buf.len;
    buf_append_str(&g_merged_delta_buf, "xref\n");

    /* Emit contiguous obj_id runs as sorted xref subsections */
    size_t i = 0;
    char line_buf[128];
    while (i < rec_cnt) {
        size_t j = i + 1;
        while (j < rec_cnt && recs[j].obj_id == recs[j - 1].obj_id + 1) {
            j++;
        }
        int start_id = recs[i].obj_id;
        int count = (int)(j - i);
        snprintf(line_buf, sizeof(line_buf), "%d %d\n", start_id, count);
        buf_append_str(&g_merged_delta_buf, line_buf);
        for (size_t k = i; k < j; k++) {
            /* ISO 32000-1 §7.5.4: exact 20-byte xref entry */
            snprintf(line_buf, sizeof(line_buf), "%010zu 00000 n \n", recs[k].rel_offset);
            buf_append_str(&g_merged_delta_buf, line_buf);
        }
        i = j;
    }

    snprintf(line_buf, sizeof(line_buf),
             "trailer\n<< /Size %d /Root %d 0 R", max_obj + 1, g_base_root_obj);
    buf_append_str(&g_merged_delta_buf, line_buf);
    if (g_base_info_obj > 0) {
        snprintf(line_buf, sizeof(line_buf), " /Info %d 0 R", g_base_info_obj);
        buf_append_str(&g_merged_delta_buf, line_buf);
    }
    snprintf(line_buf, sizeof(line_buf), " /Prev %zu", g_base_startxref);
    buf_append_str(&g_merged_delta_buf, line_buf);
    if (g_base_trailer_id[0] != '\0') {
        buf_append_str(&g_merged_delta_buf, " /ID ");
        buf_append_str(&g_merged_delta_buf, g_base_trailer_id);
    }
    snprintf(line_buf, sizeof(line_buf), " >>\nstartxref\n%zu\n%%%%EOF\n", xref_abs_off);
    buf_append_str(&g_merged_delta_buf, line_buf);

    free(recs);
    if (out_bytes) *out_bytes = g_merged_delta_buf.data;
    if (out_len) *out_len = g_merged_delta_buf.len;
    return 1;
}

static char *encode_base64(const uint8_t *in, size_t len)
{
    static const char tbl[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t out_len = 4 * ((len + 2) / 3);
    char *out = (char *)malloc(out_len + 1);
    if (!out) return NULL;
    size_t i = 0, o = 0;
    while (i < len) {
        uint32_t a = i < len ? in[i++] : 0;
        uint32_t b = i < len ? in[i++] : 0;
        uint32_t c = i < len ? in[i++] : 0;
        uint32_t triple = (a << 16) | (b << 8) | c;
        out[o++] = tbl[(triple >> 18) & 0x3f];
        out[o++] = tbl[(triple >> 12) & 0x3f];
        out[o++] = tbl[(triple >> 6) & 0x3f];
        out[o++] = tbl[triple & 0x3f];
    }
    /* Fix exact padding based on remainder */
    if (len % 3 == 1) {
        out[out_len - 2] = '=';
        out[out_len - 1] = '=';
    } else if (len % 3 == 2) {
        out[out_len - 1] = '=';
    }
    out[out_len] = '\0';
    return out;
}

int texeditor_pdf_write_delta_payload_for_ipc(char **out_b64, const char **out_path, size_t *out_byte_len)
{
    if (out_b64) *out_b64 = NULL;
    if (out_path) *out_path = NULL;
    if (out_byte_len) *out_byte_len = 0;

    const uint8_t *bytes = NULL;
    size_t len = 0;
    int rc = texeditor_pdf_assemble_merged_delta(&bytes, &len);
    if (rc <= 0 || !bytes || len == 0) return rc;

    if (out_byte_len) *out_byte_len = len;
    const char *wasm_bin = getenv("TEXEDITOR_WASM_BINARY_PDF");
    if (wasm_bin && wasm_bin[0] == '1') {
        return 1;
    }
    if (len <= TEXEDITOR_PDF_DELTA_INLINE_MAX) {
        if (out_b64) {
            *out_b64 = encode_base64(bytes, len);
        }
        return 1;
    }

    ensure_atexit_registered();
    static int delta_file_seq = 0;
    delta_file_seq++;
    int slot = delta_file_seq % 8;
    if (g_delta_temp_paths[slot][0] != '\0') {
        texeditor_unlink(g_delta_temp_paths[slot]);
        g_delta_temp_paths[slot][0] = '\0';
    }
    char tmp_dir[384];
    texeditor_get_temp_dir(tmp_dir, sizeof(tmp_dir));
    for (char *p = tmp_dir; *p; p++) {
        if (*p == '\\') *p = '/';
    }
    snprintf(g_delta_temp_paths[slot], sizeof(g_delta_temp_paths[slot]),
             "%s/texeditor_pdf_delta_%d_%d.bin", tmp_dir, texeditor_getpid(), delta_file_seq);
    if (g_delta_temp_count < 8 && delta_file_seq <= 8) g_delta_temp_count++;

    if (texeditor_atomic_write_file(g_delta_temp_paths[slot], bytes, len) == 0) {
        if (out_path) *out_path = g_delta_temp_paths[slot];
        return 1;
    }
    return -1;
}

#if TEXEDITOR_OS_WASM
EMSCRIPTEN_KEEPALIVE
#endif
const uint8_t *texeditor_wasm_get_base_pdf_ptr(void)
{
    return g_has_base_pdf ? g_mem_pdf.data : NULL;
}

#if TEXEDITOR_OS_WASM
EMSCRIPTEN_KEEPALIVE
#endif
size_t texeditor_wasm_get_base_pdf_len(void)
{
    return g_has_base_pdf ? g_mem_pdf.len : 0;
}

#if TEXEDITOR_OS_WASM
EMSCRIPTEN_KEEPALIVE
#endif
const uint8_t *texeditor_wasm_get_delta_pdf_ptr(void)
{
    return g_merged_delta_buf.data;
}

#if TEXEDITOR_OS_WASM
EMSCRIPTEN_KEEPALIVE
#endif
size_t texeditor_wasm_get_delta_pdf_len(void)
{
    return g_merged_delta_buf.len;
}
