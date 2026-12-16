/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 Yufeng Shen */
/*
 * sync_solver.c — Bi-directional Source <-> Preview Coordinate Solver.
 *
 * Extracted from display_list.c. Implements:
 *  - texeditor_hit_test[_ex]: preview (x_sp, y_sp) -> source (file_id, char_offset, macro_offset, role, group_id)
 *  - texeditor_find_glyph_by_offset[_ex]: 7-pass forward search with command-span & math-fraction resolution
 *
 * Reads page display lists exclusively through texeditor_get_page_display_list().
 * Included via engine/src/texeditor_engine.c at the bottom of pdftexdir/utils.c.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "display_list.h"
#include "vfs_aux.h"
#include "web2c_bridge.h"

static double texeditor_dist2_to_box(int32_t px, int32_t py,
                                     int32_t x0, int32_t y0, int32_t x1, int32_t y1)
{
    double dx = 0.0;
    if (px < x0) dx = (double)(x0 - px);
    else if (px > x1) dx = (double)(px - x1);
    double dy = 0.0;
    if (py < y0) dy = (double)(y0 - py);
    else if (py > y1) dy = (double)(py - y1);
    return dx * dx + dy * dy;
}

static int texeditor_is_ascii_alpha(unsigned char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

static int texeditor_is_unescaped(const char *src, size_t idx)
{
    size_t bs = 0;
    while (idx > 0 && src[idx - 1] == '\\') {
        bs++;
        idx--;
    }
    return (bs % 2) == 0;
}

static int texeditor_parse_cmd_span(const char *src, size_t src_len, uint32_t offset,
                                    uint32_t *out_start, uint32_t *out_end)
{
    if (!src || (size_t)offset >= src_len) return 0;
    size_t pos = (size_t)offset;
    size_t start = 0;
    int found = 0;
    if (src[pos] == '\\' && texeditor_is_unescaped(src, pos)) {
        start = pos;
        found = 1;
    } else if (texeditor_is_ascii_alpha((unsigned char)src[pos])) {
        size_t b = pos;
        while (b > 0 && texeditor_is_ascii_alpha((unsigned char)src[b - 1])) b--;
        if (b > 0 && src[b - 1] == '\\' && texeditor_is_unescaped(src, b - 1)) {
            start = b - 1;
            found = 1;
        }
    } else if (pos > 0 && src[pos - 1] == '\\' && texeditor_is_unescaped(src, pos - 1)) {
        start = pos - 1;
        found = 1;
    }
    if (!found) return 0;

    size_t end = start + 1;
    if (end < src_len && texeditor_is_ascii_alpha((unsigned char)src[end])) {
        while (end < src_len && texeditor_is_ascii_alpha((unsigned char)src[end])) end++;
    } else if (end < src_len) {
        end++;
    }
    *out_start = (uint32_t)start;
    *out_end = (uint32_t)end;
    return 1;
}

static const char *texeditor_vfs_source(uint16_t fid, size_t *out_len)
{
    if (out_len) *out_len = 0;
    if (fid == 0 || fid > (uint16_t)texeditor_vfs_file_count || !texeditor_vfs_files[fid - 1].in_use) {
        return NULL;
    }
    if (out_len) *out_len = texeditor_vfs_files[fid - 1].len;
    return (const char *)texeditor_vfs_files[fid - 1].data;
}

static void texeditor_expand_delim_bbox(const texeditor_display_list_t *dl, texeditor_display_glyph_t *g)
{
    if (!dl || !g || g->role != TEXEDITOR_ROLE_DELIM || g->src_tag == 0) return;
    int32_t min_x = g->x_sp;
    int32_t max_x = g->x_sp + g->width_sp;
    int32_t min_top = g->y_sp - g->height_sp;
    int32_t max_bot = g->y_sp + g->depth_sp;
    int32_t orig_x = g->x_sp;
    int count = 0;

    for (size_t i = 0; i < dl->glyph_count; i++) {
        const texeditor_display_glyph_t *it = &dl->glyphs[i];
        if (it->role != TEXEDITOR_ROLE_DELIM || it->src_tag != g->src_tag) continue;
        int32_t dx = it->x_sp - orig_x;
        if (dx < 0) dx = -dx;
        if (dx > 65536) continue;
        int32_t x0 = it->x_sp, x1 = it->x_sp + it->width_sp;
        int32_t y0 = it->y_sp - it->height_sp, y1 = it->y_sp + it->depth_sp;
        if (x0 < min_x) min_x = x0;
        if (x1 > max_x) max_x = x1;
        if (y0 < min_top) min_top = y0;
        if (y1 > max_bot) max_bot = y1;
        count++;
    }

    if (count > 1) {
        g->x_sp = min_x;
        g->width_sp = max_x - min_x;
        g->y_sp = max_bot;
        g->height_sp = max_bot - min_top;
        g->depth_sp = 0;
    }
}

static size_t texeditor_find_closing_brace(const char *src, size_t src_len, size_t open_pos)
{
    if (!src || open_pos >= src_len || src[open_pos] != '{') return 0;
    int depth = 1;
    size_t p = open_pos + 1;
    while (p < src_len && depth > 0) {
        if (src[p] == '%' && texeditor_is_unescaped(src, p)) {
            while (p < src_len && src[p] != '\n') p++;
            continue;
        }
        if (src[p] == '\\' && p + 1 < src_len && !texeditor_is_ascii_alpha((unsigned char)src[p + 1])) {
            p += 2;
            continue;
        }
        if (src[p] == '{') depth++;
        else if (src[p] == '}') {
            depth--;
            if (depth == 0) return p + 1;
        }
        p++;
    }
    return 0;
}

static size_t texeditor_skip_ws(const char *src, size_t pos, size_t end)
{
    while (pos < end && (src[pos] == ' ' || src[pos] == '\t' || src[pos] == '\r' || src[pos] == '\n')) {
        pos++;
    }
    return pos;
}

static size_t texeditor_parse_delim_cmd_end(const char *src, size_t src_len, size_t pos,
                                            int *out_is_open, int *out_is_close)
{
    if (out_is_open) *out_is_open = 0;
    if (out_is_close) *out_is_close = 0;
    if (!src || pos >= src_len || src[pos] != '\\') return 0;

    if (pos + 4 < src_len && strncmp(src + pos, "\\end", 4) == 0 &&
        !texeditor_is_ascii_alpha((unsigned char)src[pos + 4])) {
        size_t p = texeditor_skip_ws(src, pos + 4, src_len);
        size_t end = texeditor_find_closing_brace(src, src_len, p);
        if (end > 0) {
            if (out_is_close) *out_is_close = 1;
            return end;
        }
    }
    if (pos + 6 < src_len && strncmp(src + pos, "\\begin", 6) == 0 &&
        !texeditor_is_ascii_alpha((unsigned char)src[pos + 6])) {
        size_t p = texeditor_skip_ws(src, pos + 6, src_len);
        size_t end = texeditor_find_closing_brace(src, src_len, p);
        if (end > 0) {
            if (out_is_open) *out_is_open = 1;
            return end;
        }
    }
    if (pos + 6 <= src_len && strncmp(src + pos, "\\right", 6) == 0 &&
        (pos + 6 == src_len || !texeditor_is_ascii_alpha((unsigned char)src[pos + 6]))) {
        size_t p = texeditor_skip_ws(src, pos + 6, src_len);
        if (p < src_len) {
            if (src[p] == '\\' && p + 1 < src_len) {
                p++;
                if (texeditor_is_ascii_alpha((unsigned char)src[p])) {
                    while (p < src_len && texeditor_is_ascii_alpha((unsigned char)src[p])) p++;
                } else {
                    p++;
                }
            } else {
                p++;
            }
        }
        if (out_is_close) *out_is_close = 1;
        return p;
    }
    if (pos + 5 <= src_len && strncmp(src + pos, "\\left", 5) == 0 &&
        (pos + 5 == src_len || !texeditor_is_ascii_alpha((unsigned char)src[pos + 5]))) {
        size_t p = texeditor_skip_ws(src, pos + 5, src_len);
        if (p < src_len) {
            if (src[p] == '\\' && p + 1 < src_len) {
                p++;
                if (texeditor_is_ascii_alpha((unsigned char)src[p])) {
                    while (p < src_len && texeditor_is_ascii_alpha((unsigned char)src[p])) p++;
                } else {
                    p++;
                }
            } else {
                p++;
            }
        }
        if (out_is_open) *out_is_open = 1;
        return p;
    }
    return 0;
}

static size_t texeditor_parse_inline_ref_end(const char *src, size_t src_len, size_t pos)
{
    static const char *const cmds[] = {
        "ref", "eqref", "pageref", "autoref", "nameref",
        "cref", "Cref", "cite", "citep", "citet"
    };
    if (!src || pos + 3 >= src_len || src[pos] != '\\') return 0;
    size_t cs = pos + 1;
    while (cs < src_len && texeditor_is_ascii_alpha((unsigned char)src[cs])) cs++;
    size_t clen = cs - (pos + 1);
    int matched = 0;
    for (size_t i = 0; i < sizeof(cmds) / sizeof(cmds[0]); i++) {
        if (strlen(cmds[i]) == clen && strncmp(src + pos + 1, cmds[i], clen) == 0) {
            matched = 1;
            break;
        }
    }
    if (!matched) return 0;

    size_t p = texeditor_skip_ws(src, cs, src_len);
    while (p < src_len && src[p] == '[') {
        size_t q = p + 1;
        int bd = 0;
        while (q < src_len) {
            if (src[q] == '\\' && q + 1 < src_len) { q += 2; continue; }
            if (src[q] == '{') bd++;
            else if (src[q] == '}' && bd > 0) bd--;
            else if (src[q] == ']' && bd == 0) { q++; break; }
            q++;
        }
        p = texeditor_skip_ws(src, q, src_len);
    }
    return texeditor_find_closing_brace(src, src_len, p);
}

static void texeditor_token_span_for_glyph(const char *src, size_t src_len,
                                           const texeditor_display_glyph_t *g,
                                           uint32_t *out_start, uint32_t *out_end)
{
    uint32_t coff = TEXEDITOR_TAG_CHAR_OFF(g->src_tag);
    *out_start = coff;
    *out_end = coff + 1;
    if (!src || coff == 0 || (size_t)coff >= src_len) return;

    int is_cs = TEXEDITOR_TAG_IS_CS(g->src_tag);
    if (is_cs && src[coff] == '\\') {
        uint32_t cs = 0, ce = 0;
        if (texeditor_parse_cmd_span(src, src_len, coff, &cs, &ce)) {
            *out_start = cs;
            *out_end = ce;
            return;
        }
    }

    if (!is_cs && g->role == TEXEDITOR_ROLE_NONE) {
        if (g->char_code == 14 && coff + 3 <= src_len && strncmp(src + coff, "ffi", 3) == 0) {
            *out_end = coff + 3;
            return;
        }
        if (g->char_code == 15 && coff + 3 <= src_len && strncmp(src + coff, "ffl", 3) == 0) {
            *out_end = coff + 3;
            return;
        }
        if (g->char_code == 11 && coff + 2 <= src_len && strncmp(src + coff, "ff", 2) == 0) {
            *out_end = coff + 2;
            return;
        }
        if (g->char_code == 12 && coff + 2 <= src_len && strncmp(src + coff, "fi", 2) == 0) {
            *out_end = coff + 2;
            return;
        }
        if (g->char_code == 13 && coff + 2 <= src_len && strncmp(src + coff, "fl", 2) == 0) {
            *out_end = coff + 2;
            return;
        }
    }

    unsigned char lead = (unsigned char)src[coff];
    size_t ulen = 1;
    if ((lead & 0xE0) == 0xC0) ulen = 2;
    else if ((lead & 0xF0) == 0xE0) ulen = 3;
    else if ((lead & 0xF8) == 0xF0) ulen = 4;
    if (coff + ulen <= src_len) {
        *out_end = coff + (uint32_t)ulen;
    }
}

static void texeditor_fill_hit_from_glyph(const texeditor_display_list_t *dl,
                                          const texeditor_display_glyph_t *g,
                                          int32_t click_x_sp, int32_t click_y_sp,
                                          int force_side, texeditor_hit_result_t *out)
{
    texeditor_display_glyph_t box = *g;
    if (box.role == TEXEDITOR_ROLE_DELIM) {
        texeditor_expand_delim_bbox(dl, &box);
    }

    uint16_t fid = TEXEDITOR_TAG_FILE_ID(box.src_tag);
    uint32_t coff = TEXEDITOR_TAG_CHAR_OFF(box.src_tag);
    uint32_t moff = TEXEDITOR_TAG_MACRO_OFF(box.src_tag);
    size_t src_len = 0;
    const char *src = texeditor_vfs_source(fid, &src_len);

    out->file_id = fid;
    out->char_offset = coff;
    out->macro_offset = moff;
    out->role = box.role;
    out->group_id = box.group_id;
    out->is_rule = 0;
    out->x_sp = box.x_sp;
    out->y_sp = box.y_sp;
    out->width_sp = box.width_sp;
    out->height_sp = box.height_sp;
    out->depth_sp = box.depth_sp;

    if (coff > 0) {
        uint32_t ts = 0, te = 0;
        texeditor_token_span_for_glyph(src, src_len, &box, &ts, &te);
        int32_t mid_x = box.x_sp + (box.width_sp + 1) / 2;
        int is_after = (force_side > 0) ? 1 : ((force_side < 0) ? 0 : (click_x_sp > mid_x ? 1 : 0));

        out->token_end = te;
        out->is_after = (uint8_t)is_after;
        out->cursor_offset = is_after ? te : ts;

        if (is_after && src && te < src_len && src[te] == '}') {
            if (box.role == TEXEDITOR_ROLE_SUB || box.role == TEXEDITOR_ROLE_SUP) {
                /* Compute script group bounding box from display glyphs in the same braced group */
                size_t brace_start = te;
                int depth = 1;
                while (brace_start > 0 && depth > 0) {
                    brace_start--;
                    if (src[brace_start] == '}') depth++;
                    else if (src[brace_start] == '{') depth--;
                }
                int32_t slot_x1 = box.x_sp + box.width_sp;
                int32_t slot_y0 = box.y_sp - box.height_sp;
                int32_t slot_y1 = box.y_sp + box.depth_sp;
                for (size_t i = 0; i < dl->glyph_count; i++) {
                    const texeditor_display_glyph_t *it = &dl->glyphs[i];
                    if (it->role != box.role || it->src_tag == 0) continue;
                    if (TEXEDITOR_TAG_FILE_ID(it->src_tag) != fid) continue;
                    uint32_t ic = TEXEDITOR_TAG_CHAR_OFF(it->src_tag);
                    uint32_t im = TEXEDITOR_TAG_MACRO_OFF(it->src_tag);
                    uint32_t ioff = (ic > 0) ? ic : im;
                    if ((box.group_id > 0 && it->group_id == box.group_id) ||
                        (ioff > brace_start && ioff < te)) {
                        int32_t ix1 = it->x_sp + it->width_sp;
                        int32_t iy0 = it->y_sp - it->height_sp;
                        int32_t iy1 = it->y_sp + it->depth_sp;
                        if (ix1 > slot_x1) slot_x1 = ix1;
                        if (iy0 < slot_y0) slot_y0 = iy0;
                        if (iy1 > slot_y1) slot_y1 = iy1;
                    }
                }
                if (click_x_sp > slot_x1 + 32768 &&
                    (click_y_sp < slot_y0 - 32768 || click_y_sp > slot_y1 + 32768)) {
                    out->cursor_offset = te + 1;
                }
            } else if (box.role == TEXEDITOR_ROLE_NONE && moff > 0 && click_x_sp > box.x_sp + box.width_sp + 65536) {
                out->cursor_offset = te + 1;
            }
        }
        return;
    }

    /* Macro-generated glyph (coff == 0, moff > 0) */
    if (box.role == TEXEDITOR_ROLE_DELIM && moff > 0 && src) {
        int is_open = 0, is_close = 0;
        size_t cmd_end = texeditor_parse_delim_cmd_end(src, src_len, moff, &is_open, &is_close);
        int32_t mid_x = box.x_sp + (box.width_sp + 1) / 2;
        if (is_close && cmd_end > 0) {
            if (click_x_sp <= mid_x) {
                /* Inner side of closing delimiter: snap to end of rightmost cell on the clicked row */
                const texeditor_display_glyph_t *best_left = NULL;
                int32_t best_x1 = -0x7FFFFFFF;
                int32_t best_ydiff = 0x7FFFFFFF;
                for (size_t i = 0; i < dl->glyph_count; i++) {
                    const texeditor_display_glyph_t *it = &dl->glyphs[i];
                    if (it->src_tag == 0 || it->role == TEXEDITOR_ROLE_DELIM) continue;
                    if (TEXEDITOR_TAG_FILE_ID(it->src_tag) != fid) continue;
                    uint32_t ic = TEXEDITOR_TAG_CHAR_OFF(it->src_tag);
                    uint32_t im = TEXEDITOR_TAG_MACRO_OFF(it->src_tag);
                    uint32_t ioff = (ic > 0) ? ic : im;
                    if (ioff == 0 || ioff >= moff) continue;
                    int32_t ix1 = it->x_sp + it->width_sp;
                    if (ix1 > box.x_sp + 32768) continue;
                    int32_t iy0 = it->y_sp - it->height_sp - 196608;
                    int32_t iy1 = it->y_sp + it->depth_sp + 196608;
                    if (click_y_sp < iy0 || click_y_sp > iy1) continue;
                    int32_t cy = it->y_sp - it->height_sp / 2;
                    int32_t ydiff = click_y_sp > cy ? (click_y_sp - cy) : (cy - click_y_sp);
                    if (!best_left || ix1 > best_x1 + 32768 ||
                        (ix1 >= best_x1 - 32768 && ydiff < best_ydiff)) {
                        best_left = it;
                        best_x1 = ix1;
                        best_ydiff = ydiff;
                    }
                }
                if (best_left != NULL) {
                    texeditor_fill_hit_from_glyph(dl, best_left, click_x_sp, click_y_sp, 1, out);
                    return;
                }
                out->is_after = 0;
                out->cursor_offset = moff;
                out->token_end = (uint32_t)cmd_end;
                return;
            }
            out->is_after = 1;
            out->cursor_offset = (uint32_t)cmd_end;
            out->token_end = (uint32_t)cmd_end;
            return;
        }
        if (is_open && cmd_end > 0) {
            if (click_x_sp > mid_x) {
                const texeditor_display_glyph_t *best_right = NULL;
                int32_t best_x0 = 0x7FFFFFFF;
                int32_t best_ydiff = 0x7FFFFFFF;
                int32_t dx1 = box.x_sp + box.width_sp;
                for (size_t i = 0; i < dl->glyph_count; i++) {
                    const texeditor_display_glyph_t *it = &dl->glyphs[i];
                    if (it->src_tag == 0 || it->role == TEXEDITOR_ROLE_DELIM) continue;
                    if (TEXEDITOR_TAG_FILE_ID(it->src_tag) != fid) continue;
                    uint32_t ic = TEXEDITOR_TAG_CHAR_OFF(it->src_tag);
                    uint32_t im = TEXEDITOR_TAG_MACRO_OFF(it->src_tag);
                    uint32_t ioff = (ic > 0) ? ic : im;
                    if (ioff < cmd_end) continue;
                    if (it->x_sp < dx1 - 32768) continue;
                    int32_t iy0 = it->y_sp - it->height_sp - 196608;
                    int32_t iy1 = it->y_sp + it->depth_sp + 196608;
                    if (click_y_sp < iy0 || click_y_sp > iy1) continue;
                    int32_t cy = it->y_sp - it->height_sp / 2;
                    int32_t ydiff = click_y_sp > cy ? (click_y_sp - cy) : (cy - click_y_sp);
                    if (!best_right || it->x_sp < best_x0 - 32768 ||
                        (it->x_sp <= best_x0 + 32768 && ydiff < best_ydiff)) {
                        best_right = it;
                        best_x0 = it->x_sp;
                        best_ydiff = ydiff;
                    }
                }
                if (best_right != NULL) {
                    texeditor_fill_hit_from_glyph(dl, best_right, click_x_sp, click_y_sp, -1, out);
                    return;
                }
                out->is_after = 1;
                out->cursor_offset = (uint32_t)cmd_end;
                out->token_end = (uint32_t)cmd_end;
                return;
            }
            out->is_after = 0;
            out->cursor_offset = moff;
            out->token_end = (uint32_t)cmd_end;
            return;
        }
    }

    if (box.role == TEXEDITOR_ROLE_NONE && moff > 0 && src) {
        size_t ref_end = texeditor_parse_inline_ref_end(src, src_len, moff);
        if (ref_end > 0) {
            int32_t gx0 = box.x_sp, gx1 = box.x_sp + box.width_sp;
            int32_t gy0 = box.y_sp - box.height_sp, gy1 = box.y_sp + box.depth_sp;
            for (size_t i = 0; i < dl->glyph_count; i++) {
                const texeditor_display_glyph_t *it = &dl->glyphs[i];
                if (it->role != TEXEDITOR_ROLE_NONE || it->src_tag == 0) continue;
                if (TEXEDITOR_TAG_FILE_ID(it->src_tag) != fid ||
                    TEXEDITOR_TAG_CHAR_OFF(it->src_tag) != 0 ||
                    TEXEDITOR_TAG_MACRO_OFF(it->src_tag) != moff) continue;
                int32_t dy = it->y_sp - box.y_sp;
                if (dy < 0) dy = -dy;
                if (dy > 327680) continue;
                if (it->x_sp < gx0) gx0 = it->x_sp;
                if (it->x_sp + it->width_sp > gx1) gx1 = it->x_sp + it->width_sp;
                if (it->y_sp - it->height_sp < gy0) gy0 = it->y_sp - it->height_sp;
                if (it->y_sp + it->depth_sp > gy1) gy1 = it->y_sp + it->depth_sp;
            }
            if (click_x_sp > gx0 + (gx1 - gx0 + 1) / 2) {
                out->x_sp = gx0;
                out->y_sp = gy1;
                out->width_sp = gx1 - gx0;
                out->height_sp = gy1 - gy0;
                out->depth_sp = 0;
                out->is_after = 1;
                out->cursor_offset = (uint32_t)ref_end;
                out->token_end = (uint32_t)ref_end;
                return;
            }
            out->is_after = 0;
            out->cursor_offset = moff;
            out->token_end = (uint32_t)ref_end;
            return;
        }
    }

    uint32_t ts = moff, te = moff + 1;
    if (src && moff > 0 && moff < src_len) {
        texeditor_parse_cmd_span(src, src_len, moff, &ts, &te);
    }
    out->is_after = 0;
    out->cursor_offset = moff;
    out->token_end = te;
}

static void texeditor_fill_hit_from_rule(const texeditor_display_list_t *dl,
                                         const texeditor_display_rule_t *r,
                                         int32_t click_x_sp,
                                         texeditor_hit_result_t *out)
{
    uint16_t fid = TEXEDITOR_TAG_FILE_ID(r->src_tag);
    uint32_t coff = TEXEDITOR_TAG_CHAR_OFF(r->src_tag);
    uint32_t moff = TEXEDITOR_TAG_MACRO_OFF(r->src_tag);
    size_t src_len = 0;
    const char *src = texeditor_vfs_source(fid, &src_len);

    out->file_id = fid;
    out->char_offset = coff;
    out->macro_offset = moff;
    out->role = r->role;
    out->group_id = r->group_id;
    out->is_rule = 1;
    out->x_sp = r->x_sp;
    out->y_sp = r->y_sp;
    out->width_sp = r->width_sp;
    out->height_sp = r->height_sp;
    out->depth_sp = 0;

    uint32_t cs = (coff > 0) ? coff : moff;
    uint32_t ce = cs + 1;
    if (src && cs > 0 && cs < src_len) {
        texeditor_parse_cmd_span(src, src_len, cs, &cs, &ce);
    }
    out->cursor_offset = (coff > 0) ? coff : moff;
    out->token_end = ce;
    out->is_after = 0;

    if ((r->role == TEXEDITOR_ROLE_BAR || r->role == TEXEDITOR_ROLE_RADICAL) &&
        coff == 0 && moff > 0 && r->width_sp > 0 && src && moff < src_len) {
        int32_t right_cut = r->x_sp + (int32_t)(((int64_t)r->width_sp * 80) / 100);
        if (click_x_sp > right_cut) {
            size_t p = moff + 1;
            while (p < src_len && texeditor_is_ascii_alpha((unsigned char)src[p])) p++;
            p = texeditor_skip_ws(src, p, src_len);
            while (p < src_len && src[p] == '[') {
                size_t q = p + 1;
                int bd = 0;
                while (q < src_len) {
                    if (src[q] == '\\' && q + 1 < src_len) { q += 2; continue; }
                    if (src[q] == '{') bd++;
                    else if (src[q] == '}' && bd > 0) bd--;
                    else if (src[q] == ']' && bd == 0) { q++; break; }
                    q++;
                }
                p = texeditor_skip_ws(src, q, src_len);
            }
            int n_args = (r->role == TEXEDITOR_ROLE_BAR) ? 2 : 1;
            int matched_args = 0;
            for (int k = 0; k < n_args; k++) {
                p = texeditor_skip_ws(src, p, src_len);
                if (p < src_len && src[p] == '{') {
                    size_t end_b = texeditor_find_closing_brace(src, src_len, p);
                    if (end_b > p) {
                        p = end_b;
                        matched_args++;
                    } else {
                        break;
                    }
                } else {
                    break;
                }
            }
            if (matched_args == n_args && p > moff) {
                uint32_t after_off = (uint32_t)p;
                out->cursor_offset = after_off;
                out->token_end = after_off;
                out->is_after = 1;
                int32_t bx0 = r->x_sp, bx1 = r->x_sp + r->width_sp;
                int32_t by0 = r->y_sp - r->height_sp, by1 = r->y_sp;
                for (size_t i = 0; i < dl->glyph_count; i++) {
                    const texeditor_display_glyph_t *g = &dl->glyphs[i];
                    if (g->src_tag == 0 || TEXEDITOR_TAG_FILE_ID(g->src_tag) != fid) continue;
                    uint32_t gc = TEXEDITOR_TAG_CHAR_OFF(g->src_tag);
                    uint32_t gm = TEXEDITOR_TAG_MACRO_OFF(g->src_tag);
                    uint32_t goff = (gc > 0) ? gc : gm;
                    if (goff >= moff && goff < after_off) {
                        int32_t gx0 = g->x_sp, gx1 = g->x_sp + g->width_sp;
                        int32_t gy0 = g->y_sp - g->height_sp, gy1 = g->y_sp + g->depth_sp;
                        if (gx0 < bx0) bx0 = gx0;
                        if (gx1 > bx1) bx1 = gx1;
                        if (gy0 < by0) by0 = gy0;
                        if (gy1 > by1) by1 = gy1;
                    }
                }
                out->x_sp = bx0;
                out->y_sp = by1;
                out->width_sp = bx1 - bx0;
                out->height_sp = by1 - by0;
                out->depth_sp = 0;
            }
        }
    }
}

int texeditor_hit_test_resolved(int page_num, int32_t x_sp, int32_t y_sp,
                                texeditor_hit_result_t *out_res)
{
    if (!out_res) return -1;
    memset(out_res, 0, sizeof(*out_res));

    const texeditor_display_list_t *dl = texeditor_get_page_display_list(page_num);
    if (!dl) return -1;

    double best_edge_d2 = 1e30;
    double best_center_d2 = 1e30;
    const texeditor_display_glyph_t *best_g = NULL;
    const texeditor_display_rule_t *best_r = NULL;

    for (size_t i = 0; i < dl->glyph_count; i++) {
        const texeditor_display_glyph_t *g = &dl->glyphs[i];
        if (g->src_tag == 0) continue;

        int32_t x0 = g->x_sp;
        int32_t x1 = g->x_sp + g->width_sp;
        int32_t y0 = g->y_sp - g->height_sp;
        int32_t y1 = g->y_sp + g->depth_sp;

        double edge_d2 = texeditor_dist2_to_box(x_sp, y_sp, x0, y0, x1, y1);
        double cx = (double)(x0 + x1) * 0.5;
        double cy = (double)(y0 + y1) * 0.5;
        double dx = (double)x_sp - cx;
        double dy = (double)y_sp - cy;
        double center_d2 = dx * dx + dy * dy;

        if (edge_d2 < best_edge_d2 || (edge_d2 == best_edge_d2 && center_d2 < best_center_d2)) {
            best_edge_d2 = edge_d2;
            best_center_d2 = center_d2;
            best_g = g;
            best_r = NULL;
        }
    }

    if (best_edge_d2 > 0.0) {
        for (size_t i = 0; i < dl->rule_count; i++) {
            const texeditor_display_rule_t *r = &dl->rules[i];
            if (r->src_tag == 0) continue;
            int32_t x0 = r->x_sp;
            int32_t x1 = r->x_sp + r->width_sp;
            int32_t y0 = r->y_sp - r->height_sp;
            int32_t y1 = r->y_sp;
            double edge_d2 = texeditor_dist2_to_box(x_sp, y_sp, x0, y0, x1, y1);
            /* Match rules if exact bbox hit, math rule (role > 0), or within ~0.5pt */
            if (edge_d2 == 0.0 || r->role > 0 || edge_d2 <= 32768.0 * 32768.0) {
                double cx = (double)(x0 + x1) * 0.5;
                double cy = (double)(y0 + y1) * 0.5;
                double dx = (double)x_sp - cx;
                double dy = (double)y_sp - cy;
                double center_d2 = dx * dx + dy * dy;
                if (edge_d2 < best_edge_d2 ||
                    (edge_d2 == best_edge_d2 && !best_g && center_d2 < best_center_d2)) {
                    best_edge_d2 = edge_d2;
                    best_center_d2 = center_d2;
                    best_r = r;
                    best_g = NULL;
                }
            }
        }
    }

    if (best_g != NULL) {
        texeditor_fill_hit_from_glyph(dl, best_g, x_sp, y_sp, 0, out_res);
        return 0;
    }
    if (best_r != NULL) {
        texeditor_fill_hit_from_rule(dl, best_r, x_sp, out_res);
        return 0;
    }
    return -1;
}

int texeditor_hit_test_ex(int page_num, int32_t x_sp, int32_t y_sp,
                          uint16_t *out_file_id, uint32_t *out_char_off, uint32_t *out_macro_off,
                          uint8_t *out_role, uint32_t *out_group_id)
{
    texeditor_hit_result_t res;
    if (texeditor_hit_test_resolved(page_num, x_sp, y_sp, &res) != 0) {
        return -1;
    }
    if (out_file_id) *out_file_id = res.file_id;
    if (out_char_off) *out_char_off = res.char_offset;
    if (out_macro_off) *out_macro_off = res.macro_offset;
    if (out_role) *out_role = res.role;
    if (out_group_id) *out_group_id = res.group_id;
    return 0;
}

int texeditor_hit_test(int page_num, int32_t x_sp, int32_t y_sp,
                       uint16_t *out_file_id, uint32_t *out_char_off, uint32_t *out_macro_off)
{
    return texeditor_hit_test_ex(page_num, x_sp, y_sp,
                                 out_file_id, out_char_off, out_macro_off, NULL, NULL);
}

typedef struct {
    texeditor_display_glyph_t g;
    int page;
    int is_rule;
} texeditor_match_t;

static void texeditor_fill_from_glyph(texeditor_match_t *m, int page, const texeditor_display_glyph_t *g)
{
    m->g = *g;
    m->page = page;
    m->is_rule = 0;
}

static void texeditor_fill_from_rule(texeditor_match_t *m, int page, const texeditor_display_rule_t *r)
{
    memset(&m->g, 0, sizeof(m->g));
    m->g.x_sp = r->x_sp;
    m->g.y_sp = r->y_sp;
    m->g.width_sp = r->width_sp;
    m->g.height_sp = r->height_sp;
    m->g.depth_sp = 0;
    m->g.color_rgba = r->color_rgba;
    m->g.src_tag = r->src_tag;
    m->g.role = r->role;
    m->g.group_id = r->group_id;
    m->page = page;
    m->is_rule = 1;
}

static void texeditor_expand_fraction_bbox(const texeditor_display_list_t *dl, texeditor_display_glyph_t *g)
{
    if (!dl || !g || g->role != TEXEDITOR_ROLE_BAR || g->group_id == 0) return;
    uint32_t gid = g->group_id;
    int32_t min_x = g->x_sp;
    int32_t max_x = g->x_sp + g->width_sp;
    int32_t min_top = g->y_sp - g->height_sp;
    int32_t max_bot = g->y_sp + g->depth_sp;

    for (size_t i = 0; i < dl->glyph_count; i++) {
        const texeditor_display_glyph_t *it = &dl->glyphs[i];
        if (it->group_id != gid) continue;
        int32_t x0 = it->x_sp, x1 = it->x_sp + it->width_sp;
        int32_t y0 = it->y_sp - it->height_sp, y1 = it->y_sp + it->depth_sp;
        if (x0 < min_x) min_x = x0;
        if (x1 > max_x) max_x = x1;
        if (y0 < min_top) min_top = y0;
        if (y1 > max_bot) max_bot = y1;
    }
    for (size_t i = 0; i < dl->rule_count; i++) {
        const texeditor_display_rule_t *it = &dl->rules[i];
        if (it->group_id != gid) continue;
        int32_t x0 = it->x_sp, x1 = it->x_sp + it->width_sp;
        int32_t y0 = it->y_sp - it->height_sp, y1 = it->y_sp;
        if (x0 < min_x) min_x = x0;
        if (x1 > max_x) max_x = x1;
        if (y0 < min_top) min_top = y0;
        if (y1 > max_bot) max_bot = y1;
    }

    g->x_sp = min_x;
    g->width_sp = max_x - min_x;
    g->y_sp = max_bot;
    g->height_sp = max_bot - min_top;
    g->depth_sp = 0;
}

static int texeditor_finish_match(const texeditor_match_t *m, int *out_page, texeditor_display_glyph_t *out_glyph)
{
    if (out_page) *out_page = m->page;
    if (out_glyph) {
        *out_glyph = m->g;
        const texeditor_display_list_t *dl = texeditor_get_page_display_list(m->page);
        if (dl != NULL) {
            texeditor_expand_fraction_bbox(dl, out_glyph);
            texeditor_expand_delim_bbox(dl, out_glyph);
        }
    }
    return 0;
}

static int texeditor_crosses_cell_boundary(const char *src, size_t src_len,
                                           uint32_t off1, uint32_t off2)
{
    if (!src || src_len == 0 || off1 == off2) return 0;
    size_t lo = (size_t)(off1 < off2 ? off1 : off2);
    size_t hi = (size_t)(off1 < off2 ? off2 : off1);
    if (lo >= src_len) return 0;
    if (hi > src_len) hi = src_len;
    if (hi - lo > 512) return 1;

    size_t line_start = lo;
    while (line_start > 0 && src[line_start - 1] != '\n') {
        line_start--;
    }
    int in_comment = 0;
    for (size_t k = line_start; k < lo; k++) {
        if (src[k] == '%' && texeditor_is_unescaped(src, k)) {
            in_comment = 1;
            break;
        }
    }

    for (size_t p = lo; p < hi; p++) {
        if (src[p] == '\n') {
            in_comment = 0;
            continue;
        }
        if (in_comment) continue;
        if (src[p] == '%' && texeditor_is_unescaped(src, p)) {
            in_comment = 1;
            continue;
        }
        if (src[p] == '&' && texeditor_is_unescaped(src, p)) {
            return 1;
        }
        if (src[p] == '\\' && p + 1 < hi && src[p + 1] == '\\' &&
            texeditor_is_unescaped(src, p)) {
            return 1;
        }
    }
    return 0;
}

static int texeditor_crosses_math_end(const char *src, size_t src_len,
                                      uint32_t off1, uint32_t off2)
{
    if (!src || src_len == 0) return 0;
    size_t lo = (size_t)(off1 < off2 ? off1 : off2);
    size_t hi = (size_t)(off1 < off2 ? off2 : off1);
    if (lo >= src_len) return 0;
    if (hi >= src_len) hi = src_len - 1;
    if (hi - lo > 512) return 1;

    size_t line_start = lo;
    while (line_start > 0 && src[line_start - 1] != '\n') {
        line_start--;
    }
    int in_comment = 0;
    for (size_t k = line_start; k < lo; k++) {
        if (src[k] == '%' && texeditor_is_unescaped(src, k)) {
            in_comment = 1;
            break;
        }
    }

    for (size_t p = lo; p <= hi; p++) {
        if (src[p] == '\n') {
            in_comment = 0;
            continue;
        }
        if (in_comment) continue;
        if (src[p] == '%' && texeditor_is_unescaped(src, p)) {
            in_comment = 1;
            continue;
        }
        if (!texeditor_is_unescaped(src, p)) continue;
        if (src[p] == '$') return 1;
        if (src[p] == '\\' && p + 1 < src_len) {
            if (src[p + 1] == ']' || src[p + 1] == ')') return 1;
            if (p + 5 <= src_len && strncmp(src + p, "\\end{", 5) == 0) return 1;
        }
    }
    return 0;
}

static void texeditor_scan_nearest_coff_on_page(int page, uint16_t file_id, uint32_t char_offset,
                                             const char *src, size_t src_len,
                                             int use_pref, int32_t prefer_x_sp, int32_t prefer_y_sp,
                                             int *best_crosses, int32_t *best_diff,
                                             double *best_pref_d2,
                                             texeditor_match_t *best_m, int *has_best)
{
    const texeditor_display_list_t *dl = texeditor_get_page_display_list(page);
    if (!dl) return;
    for (size_t i = 0; i < dl->glyph_count; i++) {
        const texeditor_display_glyph_t *g = &dl->glyphs[i];
        uint16_t fid = TEXEDITOR_TAG_FILE_ID(g->src_tag);
        if (file_id > 0 && fid != file_id) continue;
        uint32_t coff = TEXEDITOR_TAG_CHAR_OFF(g->src_tag);
        if (coff == 0) continue;
        int crosses = texeditor_crosses_cell_boundary(src, src_len, coff, char_offset);
        int32_t signed_diff = (int32_t)coff - (int32_t)char_offset;
        int is_after = (signed_diff > 0) ? 1 : 0;
        int32_t diff = (signed_diff < 0) ? -signed_diff : signed_diff;
        int best_after = (*has_best && TEXEDITOR_TAG_CHAR_OFF(best_m->g.src_tag) > char_offset) ? 1 : 0;
        double dx = use_pref ? (double)(g->x_sp - prefer_x_sp) : 0.0;
        double dy = use_pref ? (double)(g->y_sp - prefer_y_sp) : 0.0;
        double d2 = dx * dx + dy * dy;
        int better = 0;
        if (!*has_best || crosses < *best_crosses) {
            better = 1;
        } else if (crosses == *best_crosses) {
            if (diff < *best_diff ||
                (diff == *best_diff && is_after < best_after) ||
                (use_pref && diff == *best_diff && is_after == best_after && d2 < *best_pref_d2)) {
                better = 1;
            }
        }
        if (better) {
            *best_crosses = crosses;
            *best_diff = diff;
            *best_pref_d2 = d2;
            texeditor_fill_from_glyph(best_m, page, g);
            *has_best = 1;
        }
    }
}

int texeditor_find_glyph_by_offset_pref(int page_num, uint16_t file_id, uint32_t char_offset,
                                        int prefer_page, int32_t prefer_x_sp, int32_t prefer_y_sp,
                                        int *out_page, texeditor_display_glyph_t *out_glyph)
{
    texeditor_match_t best_m;
    memset(&best_m, 0, sizeof(best_m));
    int has_best = 0;
    int best_crosses = 1;
    int32_t best_diff = 0x7FFFFFFF;
    double best_pref_d2 = 0.0;
    int use_pref = (prefer_page > 0 && prefer_y_sp > 0);

    /* If char_offset is 0 and a specific file is requested, return the first editable item
     * (preferring coff > 0 so opening/clicking byte 0 on \chapter{Title} shows caret on Title). */
    if (char_offset == 0 && file_id > 0) {
        texeditor_match_t fallback_m;
        int has_fallback = 0;
        for (int p = 1; p < TEXEDITOR_MAX_CACHED_PAGES; p++) {
            const texeditor_display_list_t *dl = texeditor_get_page_display_list(p);
            if (dl == NULL) continue;
            for (size_t i = 0; i < dl->glyph_count; i++) {
                const texeditor_display_glyph_t *g = &dl->glyphs[i];
                uint16_t fid = TEXEDITOR_TAG_FILE_ID(g->src_tag);
                if (fid != file_id) continue;
                if (!has_fallback) {
                    texeditor_fill_from_glyph(&fallback_m, p, g);
                    has_fallback = 1;
                }
                if (TEXEDITOR_TAG_CHAR_OFF(g->src_tag) > 0) {
                    texeditor_match_t m;
                    texeditor_fill_from_glyph(&m, p, g);
                    return texeditor_finish_match(&m, out_page, out_glyph);
                }
            }
            if (has_fallback) {
                return texeditor_finish_match(&fallback_m, out_page, out_glyph);
            }
        }
    } else if (char_offset == 0 && file_id == 0) {
        int start_p = page_num;
        const texeditor_display_list_t *dl = texeditor_get_page_display_list(page_num);
        if (dl == NULL) {
            start_p = 1;
            dl = texeditor_get_page_display_list(1);
        }
        if (dl && dl->glyph_count > 0) {
            texeditor_match_t m;
            for (size_t i = 0; i < dl->glyph_count; i++) {
                if (TEXEDITOR_TAG_CHAR_OFF(dl->glyphs[i].src_tag) > 0) {
                    texeditor_fill_from_glyph(&m, start_p, &dl->glyphs[i]);
                    return texeditor_finish_match(&m, out_page, out_glyph);
                }
            }
            texeditor_fill_from_glyph(&m, start_p, &dl->glyphs[0]);
            return texeditor_finish_match(&m, out_page, out_glyph);
        }
    }

    if (char_offset > 0) {
        size_t src_len = 0;
        const char *src = texeditor_vfs_source(file_id, &src_len);

        static int pages[TEXEDITOR_MAX_CACHED_PAGES];
        int npages = 0;
        int start_page = (use_pref && texeditor_get_page_display_list(prefer_page) != NULL)
                             ? prefer_page : page_num;
        if (texeditor_get_page_display_list(start_page) != NULL) {
            pages[npages++] = start_page;
            /* Pre-scan nearest glyph on start_page so local typing/cursor moves on a
             * 900-page document only search the local page neighborhood (+/-2 pages)
             * instead of scanning all 255 cached display lists on every pass. */
            texeditor_scan_nearest_coff_on_page(start_page, file_id, char_offset,
                                                src, src_len,
                                                use_pref, prefer_x_sp, prefer_y_sp,
                                                &best_crosses, &best_diff, &best_pref_d2,
                                                &best_m, &has_best);
        }
        int start_page_Scanned = (npages > 0);
        int max_p = texeditor_get_total_pages();
        if (max_p >= TEXEDITOR_MAX_CACHED_PAGES) max_p = TEXEDITOR_MAX_CACHED_PAGES - 1;
        if (has_best && best_crosses == 0 && best_diff <= 12) {
            static const int k_local_deltas[] = { 1, -1, 2, -2 };
            for (size_t di = 0; di < sizeof(k_local_deltas) / sizeof(k_local_deltas[0]); di++) {
                int cand_p = start_page + k_local_deltas[di];
                if (cand_p >= 1 && cand_p <= max_p &&
                    texeditor_get_page_display_list(cand_p) != NULL) {
                    pages[npages++] = cand_p;
                }
            }
        } else {
            int cand_pages[8];
            int n_cands = texeditor_dl_find_candidate_pages(file_id, char_offset, cand_pages, 8);
            for (int ci = 0; ci < n_cands; ci++) {
                int cp = cand_pages[ci];
                int neigh[3] = { cp, cp - 1, cp + 1 };
                for (int ni = 0; ni < 3; ni++) {
                    int p = neigh[ni];
                    if (p < 1 || p > max_p || p == start_page) continue;
                    int dup = 0;
                    for (int k = 0; k < npages; k++) {
                        if (pages[k] == p) { dup = 1; break; }
                    }
                    if (!dup && texeditor_get_page_display_list(p) != NULL) {
                        pages[npages++] = p;
                    }
                }
            }
            if (npages <= (start_page_Scanned ? 1 : 0)) {
                for (int p = 1; p <= max_p; p++) {
                    if (p == start_page || texeditor_get_page_display_list(p) == NULL) continue;
                    pages[npages++] = p;
                }
            }
        }

        uint32_t cmd_start = 0, cmd_end = 0;
        int is_cmd = texeditor_parse_cmd_span(src, src_len, char_offset, &cmd_start, &cmd_end);
        (void)cmd_end;
        unsigned char ch = (src && (size_t)char_offset < src_len) ? (unsigned char)src[char_offset] : 0;
        int is_close_brace = (!is_cmd && ch == '}');
        int is_math_struct = (!is_cmd && (ch == '{' || ch == '^' || ch == '_'));
        int is_space_or_cmd = is_cmd || ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r';

        /* Pass 1: Exact direct character offset match (coff == char_offset) */
        for (int pi = 0; pi < npages; pi++) {
            int p = pages[pi];
            const texeditor_display_list_t *dl = texeditor_get_page_display_list(p);
            texeditor_match_t best_pref;
            int has_pref = 0;
            double pass1_d2 = 0.0;
            for (size_t i = 0; i < dl->glyph_count; i++) {
                const texeditor_display_glyph_t *g = &dl->glyphs[i];
                uint16_t fid = TEXEDITOR_TAG_FILE_ID(g->src_tag);
                if (file_id > 0 && fid != file_id) continue;
                if (TEXEDITOR_TAG_CHAR_OFF(g->src_tag) != char_offset) continue;
                if (!use_pref) {
                    texeditor_fill_from_glyph(&best_pref, p, g);
                    return texeditor_finish_match(&best_pref, out_page, out_glyph);
                }
                double dx = (double)(g->x_sp - prefer_x_sp);
                double dy = (double)(g->y_sp - prefer_y_sp);
                double d2 = dx * dx + dy * dy;
                if (!has_pref || d2 < pass1_d2) {
                    pass1_d2 = d2;
                    texeditor_fill_from_glyph(&best_pref, p, g);
                    has_pref = 1;
                }
            }
            if (has_pref) {
                return texeditor_finish_match(&best_pref, out_page, out_glyph);
            }
        }

        /* Pass 2: Command-span and math macro matches BEFORE nearest-coff fallback */
        if (is_cmd) {
            /* 2a: Exact glyph produced by command (e.g. \alpha, \infty, \pi) */
            for (int pi = 0; pi < npages; pi++) {
                int p = pages[pi];
                const texeditor_display_list_t *dl = texeditor_get_page_display_list(p);
                for (size_t i = 0; i < dl->glyph_count; i++) {
                    const texeditor_display_glyph_t *g = &dl->glyphs[i];
                    uint16_t fid = TEXEDITOR_TAG_FILE_ID(g->src_tag);
                    if (file_id > 0 && fid != file_id) continue;
                    if (cmd_start > 0 && TEXEDITOR_TAG_CHAR_OFF(g->src_tag) == cmd_start &&
                        TEXEDITOR_TAG_IS_CS(g->src_tag)) {
                        texeditor_match_t m;
                        texeditor_fill_from_glyph(&m, p, g);
                        return texeditor_finish_match(&m, out_page, out_glyph);
                    }
                }
            }
            /* 2b: Math macro / delimiter / rule (\int, \sum, \bigcup, \sqrt, \frac, \{, \}, \_) */
            for (int pi = 0; pi < npages; pi++) {
                int p = pages[pi];
                const texeditor_display_list_t *dl = texeditor_get_page_display_list(p);
                for (size_t i = 0; i < dl->glyph_count; i++) {
                    const texeditor_display_glyph_t *g = &dl->glyphs[i];
                    uint16_t fid = TEXEDITOR_TAG_FILE_ID(g->src_tag);
                    if (file_id > 0 && fid != file_id) continue;
                    uint32_t coff = TEXEDITOR_TAG_CHAR_OFF(g->src_tag);
                    uint32_t moff = TEXEDITOR_TAG_MACRO_OFF(g->src_tag);
                    if (g->role > 0 && coff == 0 && moff == cmd_start) {
                        texeditor_match_t m;
                        texeditor_fill_from_glyph(&m, p, g);
                        return texeditor_finish_match(&m, out_page, out_glyph);
                    }
                }
                for (size_t i = 0; i < dl->rule_count; i++) {
                    const texeditor_display_rule_t *r = &dl->rules[i];
                    uint16_t fid = TEXEDITOR_TAG_FILE_ID(r->src_tag);
                    if (file_id > 0 && fid != file_id) continue;
                    uint32_t coff = TEXEDITOR_TAG_CHAR_OFF(r->src_tag);
                    uint32_t moff = TEXEDITOR_TAG_MACRO_OFF(r->src_tag);
                    if (r->role > 0 && coff == 0 && moff == cmd_start) {
                        texeditor_match_t m;
                        texeditor_fill_from_rule(&m, p, r);
                        return texeditor_finish_match(&m, out_page, out_glyph);
                    }
                }
            }
            /* 2c: Math wrapper command (\mathcal, \mathrm) -> first inner glyph by smallest coff */
            for (int pi = 0; pi < npages; pi++) {
                int p = pages[pi];
                const texeditor_display_list_t *dl = texeditor_get_page_display_list(p);
                texeditor_match_t cand;
                int has_cand = 0;
                uint32_t min_coff = 0xFFFFFFFFU;
                for (size_t i = 0; i < dl->glyph_count; i++) {
                    const texeditor_display_glyph_t *g = &dl->glyphs[i];
                    uint16_t fid = TEXEDITOR_TAG_FILE_ID(g->src_tag);
                    if (file_id > 0 && fid != file_id) continue;
                    uint32_t coff = TEXEDITOR_TAG_CHAR_OFF(g->src_tag);
                    uint32_t moff = TEXEDITOR_TAG_MACRO_OFF(g->src_tag);
                    if (g->role > 0 && moff == cmd_start && coff > 0 && coff < min_coff) {
                        min_coff = coff;
                        texeditor_fill_from_glyph(&cand, p, g);
                        has_cand = 1;
                    }
                }
                if (has_cand) {
                    return texeditor_finish_match(&cand, out_page, out_glyph);
                }
            }
        }
        /* Direct exact char_offset on math macro / rule */
        for (int pi = 0; pi < npages; pi++) {
            int p = pages[pi];
            const texeditor_display_list_t *dl = texeditor_get_page_display_list(p);
            for (size_t i = 0; i < dl->glyph_count; i++) {
                const texeditor_display_glyph_t *g = &dl->glyphs[i];
                uint16_t fid = TEXEDITOR_TAG_FILE_ID(g->src_tag);
                if (file_id > 0 && fid != file_id) continue;
                if (g->role > 0 && TEXEDITOR_TAG_CHAR_OFF(g->src_tag) == 0 &&
                    TEXEDITOR_TAG_MACRO_OFF(g->src_tag) == char_offset) {
                    texeditor_match_t m;
                    texeditor_fill_from_glyph(&m, p, g);
                    return texeditor_finish_match(&m, out_page, out_glyph);
                }
            }
            for (size_t i = 0; i < dl->rule_count; i++) {
                const texeditor_display_rule_t *r = &dl->rules[i];
                uint16_t fid = TEXEDITOR_TAG_FILE_ID(r->src_tag);
                if (file_id > 0 && fid != file_id) continue;
                if (r->role > 0 && TEXEDITOR_TAG_CHAR_OFF(r->src_tag) == 0 &&
                    TEXEDITOR_TAG_MACRO_OFF(r->src_tag) == char_offset) {
                    texeditor_match_t m;
                    texeditor_fill_from_rule(&m, p, r);
                    return texeditor_finish_match(&m, out_page, out_glyph);
                }
            }
        }

        /* Pass 3: Closing brace '}' -> largest source item offset < char_offset (right edge) across pages */
        if (is_close_brace) {
            texeditor_match_t cand;
            int has_cand = 0;
            uint32_t max_off = 0;
            int cand_page = -1;
            for (int pi = 0; pi < npages; pi++) {
                int p = pages[pi];
                const texeditor_display_list_t *dl = texeditor_get_page_display_list(p);
                for (size_t i = 0; i < dl->glyph_count; i++) {
                    const texeditor_display_glyph_t *g = &dl->glyphs[i];
                    uint16_t fid = TEXEDITOR_TAG_FILE_ID(g->src_tag);
                    if (file_id > 0 && fid != file_id) continue;
                    uint32_t coff = TEXEDITOR_TAG_CHAR_OFF(g->src_tag);
                    uint32_t moff = TEXEDITOR_TAG_MACRO_OFF(g->src_tag);
                    uint32_t item_off = (coff > 0) ? coff : (g->role > 0 ? moff : 0);
                    if (item_off > 0 && item_off < char_offset && (char_offset - item_off) <= 64 &&
                        !texeditor_crosses_cell_boundary(src, src_len, item_off, char_offset) &&
                        (item_off > max_off || (has_cand && p == cand_page && item_off == max_off))) {
                        max_off = item_off;
                        cand_page = p;
                        texeditor_fill_from_glyph(&cand, p, g);
                        has_cand = 1;
                    }
                }
                for (size_t i = 0; i < dl->rule_count; i++) {
                    const texeditor_display_rule_t *r = &dl->rules[i];
                    uint16_t fid = TEXEDITOR_TAG_FILE_ID(r->src_tag);
                    if (file_id > 0 && fid != file_id) continue;
                    uint32_t coff = TEXEDITOR_TAG_CHAR_OFF(r->src_tag);
                    uint32_t moff = TEXEDITOR_TAG_MACRO_OFF(r->src_tag);
                    uint32_t item_off = (coff > 0) ? coff : (r->role > 0 ? moff : 0);
                    if (item_off > 0 && item_off < char_offset && (char_offset - item_off) <= 64 &&
                        !texeditor_crosses_cell_boundary(src, src_len, item_off, char_offset) &&
                        item_off > max_off) {
                        max_off = item_off;
                        cand_page = p;
                        texeditor_fill_from_rule(&cand, p, r);
                        has_cand = 1;
                    }
                }
            }
            if (has_cand) {
                return texeditor_finish_match(&cand, out_page, out_glyph);
            }
        }

        /* Pass 4: Structural math syntax ('{', '^', '_') and math spacing/cmds (' ', '\,', '\quad') */
        if (is_math_struct || is_space_or_cmd) {
            for (int pi = 0; pi < npages; pi++) {
                int p = pages[pi];
                const texeditor_display_list_t *dl = texeditor_get_page_display_list(p);
                int has_prev_math = 0;
                texeditor_match_t next_cand;
                int has_next_math = 0;
                uint32_t min_next_off = 0xFFFFFFFFU;

                for (size_t i = 0; i < dl->glyph_count; i++) {
                    const texeditor_display_glyph_t *g = &dl->glyphs[i];
                    if (g->role == 0) continue;
                    uint16_t fid = TEXEDITOR_TAG_FILE_ID(g->src_tag);
                    if (file_id > 0 && fid != file_id) continue;
                    uint32_t coff = TEXEDITOR_TAG_CHAR_OFF(g->src_tag);
                    uint32_t moff = TEXEDITOR_TAG_MACRO_OFF(g->src_tag);
                    uint32_t item_off = (coff > 0) ? coff : moff;
                    if (item_off == 0) continue;
                    if (texeditor_crosses_cell_boundary(src, src_len, item_off, char_offset)) continue;
                    if (item_off < char_offset && (char_offset - item_off) <= 32) {
                        has_prev_math = 1;
                    } else if (item_off >= char_offset && (item_off - char_offset) <= 32 && item_off < min_next_off &&
                               !texeditor_crosses_math_end(src, src_len, char_offset, item_off)) {
                        min_next_off = item_off;
                        texeditor_fill_from_glyph(&next_cand, p, g);
                        has_next_math = 1;
                    }
                }
                for (size_t i = 0; i < dl->rule_count; i++) {
                    const texeditor_display_rule_t *r = &dl->rules[i];
                    if (r->role == 0) continue;
                    uint16_t fid = TEXEDITOR_TAG_FILE_ID(r->src_tag);
                    if (file_id > 0 && fid != file_id) continue;
                    uint32_t coff = TEXEDITOR_TAG_CHAR_OFF(r->src_tag);
                    uint32_t moff = TEXEDITOR_TAG_MACRO_OFF(r->src_tag);
                    uint32_t item_off = (coff > 0) ? coff : moff;
                    if (item_off == 0) continue;
                    if (texeditor_crosses_cell_boundary(src, src_len, item_off, char_offset)) continue;
                    if (item_off < char_offset && (char_offset - item_off) <= 32) {
                        has_prev_math = 1;
                    } else if (item_off >= char_offset && (item_off - char_offset) <= 32 && item_off < min_next_off &&
                               !texeditor_crosses_math_end(src, src_len, char_offset, item_off)) {
                        min_next_off = item_off;
                        texeditor_fill_from_rule(&next_cand, p, r);
                        has_next_math = 1;
                    }
                }
                if (has_next_math && (is_math_struct || has_prev_math)) {
                    return texeditor_finish_match(&next_cand, out_page, out_glyph);
                }
            }
        }

        /* Pass 5: Nearest non-zero coff fallback on the preferred/requested page (prose continuity) */
        if (!start_page_Scanned) {
            texeditor_scan_nearest_coff_on_page(start_page, file_id, char_offset,
                                                src, src_len,
                                                use_pref, prefer_x_sp, prefer_y_sp,
                                                &best_crosses, &best_diff, &best_pref_d2,
                                                &best_m, &has_best);
        }
        if (has_best && (best_diff <= 20 || (best_crosses == 0 && best_diff <= 64))) {
            return texeditor_finish_match(&best_m, out_page, out_glyph);
        }

        /* Pass 6: Prose macro expansion match (coff == 0 && (moff == char_offset || moff == cmd_start)) */
        for (int pi = 0; pi < npages; pi++) {
            int p = pages[pi];
            const texeditor_display_list_t *dl = texeditor_get_page_display_list(p);
            for (size_t i = 0; i < dl->glyph_count; i++) {
                const texeditor_display_glyph_t *g = &dl->glyphs[i];
                uint16_t fid = TEXEDITOR_TAG_FILE_ID(g->src_tag);
                if (file_id > 0 && fid != file_id) continue;
                uint32_t coff = TEXEDITOR_TAG_CHAR_OFF(g->src_tag);
                uint32_t moff = TEXEDITOR_TAG_MACRO_OFF(g->src_tag);
                if (coff == 0 && moff > 0 && (moff == char_offset || (is_cmd && moff == cmd_start))) {
                    texeditor_match_t m;
                    texeditor_fill_from_glyph(&m, p, g);
                    return texeditor_finish_match(&m, out_page, out_glyph);
                }
            }
        }

        /* Pass 7: Nearest non-zero coff fallback across all other cached pages */
        for (int p = 1; p <= max_p; p++) {
            if (p == start_page) continue;
            texeditor_scan_nearest_coff_on_page(p, file_id, char_offset,
                                                src, src_len,
                                                use_pref, prefer_x_sp, prefer_y_sp,
                                                &best_crosses, &best_diff, &best_pref_d2,
                                                &best_m, &has_best);
        }
    }

    if (has_best && (best_diff <= 100 || (file_id > 0 && char_offset == 0))) {
        return texeditor_finish_match(&best_m, out_page, out_glyph);
    }

    return -1;
}

int texeditor_find_glyph_by_offset_ex(int page_num, uint16_t file_id, uint32_t char_offset,
                                      int *out_page, texeditor_display_glyph_t *out_glyph)
{
    return texeditor_find_glyph_by_offset_pref(page_num, file_id, char_offset, 0, 0, 0, out_page, out_glyph);
}

int texeditor_find_glyph_by_offset(int page_num, uint32_t char_offset,
                                   int *out_page, texeditor_display_glyph_t *out_glyph)
{
    return texeditor_find_glyph_by_offset_ex(page_num, 0, char_offset, out_page, out_glyph);
}
