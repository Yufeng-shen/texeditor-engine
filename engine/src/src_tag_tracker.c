/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 Yufeng Shen */
/*
 * src_tag_tracker.c — Source Tag Shadow Memory & WEB Scanner Hooks.
 *
 * Extracted from display_list.c. Maintains parallel shadow arrays
 * texeditor_mem_src_tag[] and texeditor_mem_role_group[] alongside Web2C's
 * zmem[], plus macro/lookahead/clean_box stacks across TeX macro expansion
 * and math noad conversion.
 *
 * Included via engine/src/texeditor_engine.c at the bottom of pdftexdir/utils.c.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "display_list.h"
#include "vfs_aux.h"
#include "arena_cow.h"
#include "web2c_bridge.h"

#define TEXEDITOR_MAX_IN_STACK 1024
#define TEXEDITOR_CLEAN_BOX_STACK 128
#define TEXEDITOR_LOOKAHEAD_STACK 256

uint64_t *texeditor_ymem_src_tag = NULL;
uint64_t *texeditor_mem_src_tag = NULL;
uint64_t *texeditor_ymem_role_group = NULL;
uint64_t *texeditor_mem_role_group = NULL;


static uint64_t texeditor_cur_src_tag = 0;
static uint64_t texeditor_last_user_src_tag = 0;
static uint8_t  texeditor_cur_role = TEXEDITOR_ROLE_NONE;
static uint32_t texeditor_cur_group_id = 0;
static uint32_t texeditor_next_group_id = 1;
static uint8_t  texeditor_next_clean_role = TEXEDITOR_ROLE_NONE;
static int      texeditor_mlist_depth = 0;

#define TEXEDITOR_ALIGN_ID_STACK 64
static uint32_t texeditor_align_id_stack[TEXEDITOR_ALIGN_ID_STACK];
static int      texeditor_align_id_sp = 0;
static uint32_t texeditor_next_align_id = 1;

static inline uint64_t texeditor_cur_rg(void)
{
    return TEXEDITOR_RG_MAKE(texeditor_cur_role, texeditor_cur_group_id);
}

#define TEXEDITOR_CLEAN_BOX_STACK 128
typedef struct {
    uint64_t src_tag;
    uint8_t role;
    uint32_t group_id;
    uint8_t box_role;
    uint32_t box_group_id;
} texeditor_clean_box_frame_t;
static texeditor_clean_box_frame_t texeditor_clean_box_stack[TEXEDITOR_CLEAN_BOX_STACK];
static int texeditor_clean_box_sp = 0;
static uint32_t texeditor_tok_start_loc = 0;
static halfword texeditor_tok_list_loc = 0;
static uint32_t texeditor_last_cs_offset = 0;
static uint16_t texeditor_last_cs_file_id = 0;
static halfword texeditor_last_cs = 0;
static uint32_t texeditor_cur_macro_call_offset = 0;
static uint32_t texeditor_macro_call_stack[TEXEDITOR_MAX_IN_STACK];
static uint16_t texeditor_macro_call_fid[TEXEDITOR_MAX_IN_STACK];
static uint32_t texeditor_macro_frame_char_off[TEXEDITOR_MAX_IN_STACK];
static halfword texeditor_macro_frame_start[TEXEDITOR_MAX_IN_STACK];
static uint8_t  texeditor_macro_frame_active[TEXEDITOR_MAX_IN_STACK];
static int32_t  texeditor_macro_frame_inopen[TEXEDITOR_MAX_IN_STACK];
static int      texeditor_active_macro_indices[TEXEDITOR_MAX_IN_STACK];
static int      texeditor_active_macro_sp = 0;

typedef struct {
    int      valid;
    int      saved_n;
    uint32_t macro_call_stack[TEXEDITOR_MAX_IN_STACK];
    uint16_t macro_call_fid[TEXEDITOR_MAX_IN_STACK];
    uint32_t macro_frame_char_off[TEXEDITOR_MAX_IN_STACK];
    halfword macro_frame_start[TEXEDITOR_MAX_IN_STACK];
    uint8_t  macro_frame_active[TEXEDITOR_MAX_IN_STACK];
    int32_t  macro_frame_inopen[TEXEDITOR_MAX_IN_STACK];
    int      active_macro_indices[TEXEDITOR_MAX_IN_STACK];
    int      active_macro_sp;
} texeditor_dl_retypeset_saved_t;

static texeditor_dl_retypeset_saved_t texeditor_dl_retypeset_saved;
static uint32_t texeditor_pending_macro_off = 0;
static uint16_t texeditor_pending_macro_fid = 0;
static uint32_t texeditor_pending_macro_char_off = 0;
static uint8_t  texeditor_pending_macro_active = 0;

static int      texeditor_in_futurelet = 0;
static uint64_t texeditor_fl_tag[TEXEDITOR_LOOKAHEAD_STACK];
static uint32_t texeditor_fl_off[TEXEDITOR_LOOKAHEAD_STACK];
static uint32_t texeditor_fl_coff[TEXEDITOR_LOOKAHEAD_STACK];
static uint16_t texeditor_fl_fid[TEXEDITOR_LOOKAHEAD_STACK];
static uint8_t  texeditor_fl_active[TEXEDITOR_LOOKAHEAD_STACK];
static int      texeditor_fl_sp = 0;

static uint64_t texeditor_exp_tag[TEXEDITOR_LOOKAHEAD_STACK];
static uint32_t texeditor_exp_off[TEXEDITOR_LOOKAHEAD_STACK];
static uint32_t texeditor_exp_coff[TEXEDITOR_LOOKAHEAD_STACK];
static uint16_t texeditor_exp_fid[TEXEDITOR_LOOKAHEAD_STACK];
static uint8_t  texeditor_exp_active[TEXEDITOR_LOOKAHEAD_STACK];
static int      texeditor_exp_sp = 0;

/*
 * Allocate shadow mem_src_tag array outside the Arena
 */
void texeditor_src_tag_init(void)
{
    if (iniversion) return;
    if (texeditor_mem_src_tag == NULL && memmax > memmin) {
        size_t count = (size_t)(memmax - memmin + 1);
        texeditor_ymem_src_tag = (uint64_t *)calloc(count, sizeof(uint64_t));
        if (texeditor_ymem_src_tag != NULL) {
            texeditor_mem_src_tag = texeditor_ymem_src_tag - memmin;
        }
        texeditor_ymem_role_group = (uint64_t *)calloc(count, sizeof(uint64_t));
        if (texeditor_ymem_role_group != NULL) {
            texeditor_mem_role_group = texeditor_ymem_role_group - memmin;
        }
    }
}

static void texeditor_dl_reset_transient_scalars(void)
{
    texeditor_cur_src_tag = 0;
    texeditor_last_user_src_tag = 0;
    texeditor_cur_role = TEXEDITOR_ROLE_NONE;
    texeditor_cur_group_id = 0;
    texeditor_next_clean_role = TEXEDITOR_ROLE_NONE;
    texeditor_mlist_depth = 0;
    texeditor_clean_box_sp = 0;
    texeditor_tok_start_loc = 0;
    texeditor_tok_list_loc = 0;
    texeditor_last_cs_offset = 0;
    texeditor_last_cs_file_id = 0;
    texeditor_last_cs = 0;
    texeditor_cur_macro_call_offset = 0;
    texeditor_pending_macro_off = 0;
    texeditor_pending_macro_fid = 0;
    texeditor_pending_macro_char_off = 0;
    texeditor_pending_macro_active = 0;
    texeditor_in_futurelet = 0;
    texeditor_fl_sp = 0;
    texeditor_exp_sp = 0;
    texeditor_align_id_sp = 0;
}


void texeditor_src_tag_reset_all(void)
{
    memset(texeditor_macro_call_stack, 0, sizeof(texeditor_macro_call_stack));
    memset(texeditor_macro_call_fid, 0, sizeof(texeditor_macro_call_fid));
    memset(texeditor_macro_frame_char_off, 0, sizeof(texeditor_macro_frame_char_off));
    memset(texeditor_macro_frame_start, 0, sizeof(texeditor_macro_frame_start));
    memset(texeditor_macro_frame_active, 0, sizeof(texeditor_macro_frame_active));
    memset(texeditor_macro_frame_inopen, 0, sizeof(texeditor_macro_frame_inopen));
    memset(texeditor_active_macro_indices, 0, sizeof(texeditor_active_macro_indices));
    texeditor_active_macro_sp = 0;
    memset(&texeditor_dl_retypeset_saved, 0, sizeof(texeditor_dl_retypeset_saved));
    texeditor_dl_reset_transient_scalars();
    texeditor_next_group_id = 1;
    texeditor_next_align_id = 1;
    texeditor_src_tag_init();
}

void texeditor_src_tag_free(void)
{
    if (texeditor_ymem_src_tag != NULL && !texeditor_arena_contains(texeditor_ymem_src_tag)) {
        free(texeditor_ymem_src_tag);
    }
    texeditor_ymem_src_tag = NULL;
    texeditor_mem_src_tag = NULL;
    if (texeditor_ymem_role_group != NULL && !texeditor_arena_contains(texeditor_ymem_role_group)) {
        free(texeditor_ymem_role_group);
    }
    texeditor_ymem_role_group = NULL;
    texeditor_mem_role_group = NULL;
}

void texeditor_dl_begin_retypeset(void)
{
    int n = (int)inputptr + 1;
    if (n < 0) n = 0;
    if (n > TEXEDITOR_MAX_IN_STACK) n = TEXEDITOR_MAX_IN_STACK;

    while (texeditor_active_macro_sp > 0 &&
           texeditor_active_macro_indices[texeditor_active_macro_sp - 1] >= n) {
        texeditor_active_macro_sp--;
    }
    if (n < TEXEDITOR_MAX_IN_STACK) {
        size_t rem = (size_t)(TEXEDITOR_MAX_IN_STACK - n);
        memset(&texeditor_macro_call_stack[n], 0, rem * sizeof(uint32_t));
        memset(&texeditor_macro_call_fid[n], 0, rem * sizeof(uint16_t));
        memset(&texeditor_macro_frame_char_off[n], 0, rem * sizeof(uint32_t));
        memset(&texeditor_macro_frame_start[n], 0, rem * sizeof(halfword));
        memset(&texeditor_macro_frame_active[n], 0, rem * sizeof(uint8_t));
        memset(&texeditor_macro_frame_inopen[n], 0, rem * sizeof(int32_t));
    }

    texeditor_dl_reset_transient_scalars();

    texeditor_dl_retypeset_saved.saved_n = n;
    texeditor_dl_retypeset_saved.active_macro_sp = texeditor_active_macro_sp;
    if (n > 0) {
        memcpy(texeditor_dl_retypeset_saved.macro_call_stack, texeditor_macro_call_stack, (size_t)n * sizeof(uint32_t));
        memcpy(texeditor_dl_retypeset_saved.macro_call_fid, texeditor_macro_call_fid, (size_t)n * sizeof(uint16_t));
        memcpy(texeditor_dl_retypeset_saved.macro_frame_char_off, texeditor_macro_frame_char_off, (size_t)n * sizeof(uint32_t));
        memcpy(texeditor_dl_retypeset_saved.macro_frame_start, texeditor_macro_frame_start, (size_t)n * sizeof(halfword));
        memcpy(texeditor_dl_retypeset_saved.macro_frame_active, texeditor_macro_frame_active, (size_t)n * sizeof(uint8_t));
        memcpy(texeditor_dl_retypeset_saved.macro_frame_inopen, texeditor_macro_frame_inopen, (size_t)n * sizeof(int32_t));
    }
    if (texeditor_active_macro_sp > 0) {
        memcpy(texeditor_dl_retypeset_saved.active_macro_indices, texeditor_active_macro_indices,
               (size_t)texeditor_active_macro_sp * sizeof(int));
    }
    texeditor_dl_retypeset_saved.valid = 1;
}

void texeditor_dl_abort_retypeset(void)
{
    if (texeditor_dl_retypeset_saved.valid) {
        int n = texeditor_dl_retypeset_saved.saved_n;
        if (n < 0) n = 0;
        if (n > TEXEDITOR_MAX_IN_STACK) n = TEXEDITOR_MAX_IN_STACK;
        if (n > 0) {
            memcpy(texeditor_macro_call_stack, texeditor_dl_retypeset_saved.macro_call_stack, (size_t)n * sizeof(uint32_t));
            memcpy(texeditor_macro_call_fid, texeditor_dl_retypeset_saved.macro_call_fid, (size_t)n * sizeof(uint16_t));
            memcpy(texeditor_macro_frame_char_off, texeditor_dl_retypeset_saved.macro_frame_char_off, (size_t)n * sizeof(uint32_t));
            memcpy(texeditor_macro_frame_start, texeditor_dl_retypeset_saved.macro_frame_start, (size_t)n * sizeof(halfword));
            memcpy(texeditor_macro_frame_active, texeditor_dl_retypeset_saved.macro_frame_active, (size_t)n * sizeof(uint8_t));
            memcpy(texeditor_macro_frame_inopen, texeditor_dl_retypeset_saved.macro_frame_inopen, (size_t)n * sizeof(int32_t));
        }
        if (n < TEXEDITOR_MAX_IN_STACK) {
            size_t rem = (size_t)(TEXEDITOR_MAX_IN_STACK - n);
            memset(&texeditor_macro_call_stack[n], 0, rem * sizeof(uint32_t));
            memset(&texeditor_macro_call_fid[n], 0, rem * sizeof(uint16_t));
            memset(&texeditor_macro_frame_char_off[n], 0, rem * sizeof(uint32_t));
            memset(&texeditor_macro_frame_start[n], 0, rem * sizeof(halfword));
            memset(&texeditor_macro_frame_active[n], 0, rem * sizeof(uint8_t));
            memset(&texeditor_macro_frame_inopen[n], 0, rem * sizeof(int32_t));
        }
        int sp = texeditor_dl_retypeset_saved.active_macro_sp;
        if (sp < 0) sp = 0;
        if (sp > TEXEDITOR_MAX_IN_STACK) sp = TEXEDITOR_MAX_IN_STACK;
        texeditor_active_macro_sp = sp;
        if (sp > 0) {
            memcpy(texeditor_active_macro_indices, texeditor_dl_retypeset_saved.active_macro_indices,
                   (size_t)sp * sizeof(int));
        }
        texeditor_dl_retypeset_saved.valid = 0;
    } else {
        memset(texeditor_macro_call_stack, 0, sizeof(texeditor_macro_call_stack));
        memset(texeditor_macro_call_fid, 0, sizeof(texeditor_macro_call_fid));
        memset(texeditor_macro_frame_char_off, 0, sizeof(texeditor_macro_frame_char_off));
        memset(texeditor_macro_frame_start, 0, sizeof(texeditor_macro_frame_start));
        memset(texeditor_macro_frame_active, 0, sizeof(texeditor_macro_frame_active));
        memset(texeditor_macro_frame_inopen, 0, sizeof(texeditor_macro_frame_inopen));
        texeditor_active_macro_sp = 0;
    }
    texeditor_dl_reset_transient_scalars();
}

/*
 * Hook: get_avail()
 */
void texeditorsrctaggetavail(halfword p)
{
    if (iniversion) return;
    if (texeditor_mem_src_tag == NULL) texeditor_src_tag_init();
    if (texeditor_mem_src_tag != NULL && p >= memmin && p <= memmax) {
        texeditor_mem_src_tag[p] = texeditor_cur_src_tag;
        if (texeditor_mem_role_group != NULL) {
            texeditor_mem_role_group[p] = texeditor_cur_rg();
        }
    }
}

/*
 * Hook: get_node(s)
 */
void texeditorsrctaggetnode(halfword r, integer s)
{
    if (iniversion) return;
    if (texeditor_mem_src_tag == NULL) texeditor_src_tag_init();
    if (texeditor_mem_src_tag != NULL && r >= memmin && r <= memmax) {
        texeditor_mem_src_tag[r] = texeditor_cur_src_tag;
        if (texeditor_mem_role_group != NULL) {
            texeditor_mem_role_group[r] = texeditor_cur_rg();
        }
        /* Words r+1 .. r+s-1 (noad fields such as nucleus/supscr/subscr) start
         * untagged so that stale tags from a previous owner of this memory
         * never leak into a new node. They are tagged explicitly by the
         * texeditorsrctagfield / texeditorsrctagcopyfield hooks. */
        for (integer i = 1; i < s && r + i <= memmax; i++) {
            texeditor_mem_src_tag[r + i] = 0;
            if (texeditor_mem_role_group != NULL) {
                texeditor_mem_role_group[r + i] = 0;
            }
        }
    }
}

/*
 * Hook: copy_node_list(p) -> node r
 */
void texeditorsrctagcopynode(halfword r, halfword p)
{
    if (iniversion || texeditor_mem_src_tag == NULL) return;
    if (r >= memmin && r <= memmax && p >= memmin && p <= memmax) {
        texeditor_mem_src_tag[r] = texeditor_mem_src_tag[p];
        if (texeditor_mem_role_group != NULL) {
            texeditor_mem_role_group[r] = texeditor_mem_role_group[p];
        }
        if (p < himemmin && r < himemmin) {
            quarterword t = zmem[p].hh.b0;
            if (t == 6 && p + 1 <= memmax && r + 1 <= memmax) { /* ligature_node */
                texeditor_mem_src_tag[r + 1] = texeditor_mem_src_tag[p + 1];
                if (texeditor_mem_role_group != NULL) {
                    texeditor_mem_role_group[r + 1] = texeditor_mem_role_group[p + 1];
                }
            } else if (t == 40 && p + 2 <= memmax && r + 2 <= memmax) { /* margin_kern_node */
                halfword cp_p = zmem[p + 2].hh.v.LH;
                halfword cp_r = zmem[r + 2].hh.v.LH;
                if (cp_p >= memmin && cp_p <= memmax && cp_r >= memmin && cp_r <= memmax) {
                    texeditor_mem_src_tag[cp_r] = texeditor_mem_src_tag[cp_p];
                    if (texeditor_mem_role_group != NULL) {
                        texeditor_mem_role_group[cp_r] = texeditor_mem_role_group[cp_p];
                    }
                }
            }
        }
    }
}

/*
 * Macro call frames
 *
 * texeditor_macro_call_stack[i] holds the SOURCE OFFSET of the call site of the
 * macro whose body is the token list at input-stack level i (0 = no frame), and
 * texeditor_macro_call_fid[i] the id of the file containing that call site. A
 * frame is registered by texeditorsrctagmacroframe() right after TeX pushes the
 * macro body, and validated on every lookup against the live input stack (same
 * level, still a macro token list, same list head), so entries left behind by
 * TeX's stack-saving tricks can never leak a bogus call site.
 */
static int texeditor_macro_frame_valid(int i)
{
    if (i < 1 || i >= TEXEDITOR_MAX_IN_STACK || i > inputptr) return 0;
    if (!texeditor_macro_frame_active[i]) return 0;
    const instaterecord *r = (i == inputptr) ? &curinput : &inputstack[i];
    return r->statefield == TEXEDITOR_TOKEN_LIST && (r->indexfield == TEXEDITOR_INDEX_MACRO /* macro */ || r->indexfield == TEXEDITOR_INDEX_BACKED_UP /* backed_up */) &&
           r->startfield == texeditor_macro_frame_start[i];
}

static void texeditor_push_active_macro_frame(int idx)
{
    if (idx < 1 || idx >= TEXEDITOR_MAX_IN_STACK) return;
    while (texeditor_active_macro_sp > 0 &&
           texeditor_active_macro_indices[texeditor_active_macro_sp - 1] >= idx) {
        texeditor_active_macro_sp--;
    }
    if (texeditor_active_macro_sp < TEXEDITOR_MAX_IN_STACK) {
        texeditor_active_macro_indices[texeditor_active_macro_sp++] = idx;
    }
    texeditor_macro_frame_inopen[idx] = (int32_t)inopen;
}

/* Innermost valid macro frame above any external file boundary, or 0 (O(1) amortized). */
static int texeditor_find_macro_frame(void)
{
    if (curinput.statefield != TEXEDITOR_TOKEN_LIST) {
        return 0;
    }
    while (texeditor_active_macro_sp > 0) {
        int i = texeditor_active_macro_indices[texeditor_active_macro_sp - 1];
        if (!texeditor_macro_frame_valid(i)) {
            texeditor_active_macro_sp--;
            continue;
        }
        /* Do not cross an open file boundary (\include, \usepackage, etc.). */
        if (texeditor_macro_frame_inopen[i] != (int32_t)inopen) {
            return 0;
        }
        return i;
    }
    return 0;
}

/*
 * Hook: end_token_list
 */
void texeditorsrctagendtokenlist(void)
{
    if (iniversion) return;
    if (inputptr < TEXEDITOR_MAX_IN_STACK) {
        texeditor_macro_call_stack[inputptr] = 0;
        texeditor_macro_call_fid[inputptr] = 0;
        texeditor_macro_frame_char_off[inputptr] = 0;
        texeditor_macro_frame_start[inputptr] = 0;
        texeditor_macro_frame_active[inputptr] = 0;
        texeditor_macro_frame_inopen[inputptr] = 0;
    }
    while (texeditor_active_macro_sp > 0 &&
           texeditor_active_macro_indices[texeditor_active_macro_sp - 1] >= inputptr) {
        texeditor_active_macro_sp--;
    }
}

static int texeditor_c0_captured = 0;
static int texeditor_checkpoint1_post_preamble = 0;
static int texeditor_at_big_switch = 0;
static int texeditor_gxt_nested_depth = 0;
extern int texeditor_should_skip_pdf_shipout(void);
extern int texeditor_is_worker_enabled(void);

void texeditorbigswitchenter(void)
{
    texeditor_at_big_switch = 1;
    texeditor_gxt_nested_depth = 0;
}

void texeditorbigswitchleave(void)
{
    texeditor_at_big_switch = 0;
}

void texeditorgxtnestedbegin(void)
{
    texeditor_gxt_nested_depth++;
}

void texeditorgxtnestedend(void)
{
    if (texeditor_gxt_nested_depth > 0) {
        texeditor_gxt_nested_depth--;
    }
}

void texeditor_reset_big_switch_state(void)
{
    texeditor_at_big_switch = 0;
    texeditor_gxt_nested_depth = 0;
}

static int texeditor_buffer_matches_doc_arg(int loc, int limit)
{
    while (loc <= limit && ((unsigned char)buffer[loc] == ' ' || (unsigned char)buffer[loc] == '\t')) {
        loc++;
    }
    if (loc + 9 > limit) return 0;
    static const char doc_arg[10] = "{document}";
    for (int k = 0; k < 10; k++) {
        if ((unsigned char)buffer[loc + k] != (unsigned char)doc_arg[k]) {
            return 0;
        }
    }
    return 1;
}

static int texeditor_buffer_matches_begin_doc(int loc, int limit)
{
    if (loc + 5 > limit) return 0;
    static const char begin_cs[6] = "\\begin";
    for (int k = 0; k < 6; k++) {
        if ((unsigned char)buffer[loc + k] != (unsigned char)begin_cs[k]) {
            return 0;
        }
    }
    return texeditor_buffer_matches_doc_arg(loc + 6, limit);
}

static int texeditor_token_is_begin_cs(halfword tok)
{
    if (tok < 4095) return 0;
    halfword cs = tok - 4095;
    if (cs < hashoffset || cs > hashtop) return 0;
    if (cs >= 15526 && cs < 17626) return 0;
    strnumber sn = hash[cs].v.RH;
    if (sn <= 0 || sn >= strptr) return 0;
    if (strstart[sn + 1] - strstart[sn] != 5) return 0;
    return memcmp(&strpool[strstart[sn]], "begin", 5) == 0;
}

void texeditor_reset_preamble_capture_flags(int reset_c1_only)
{
    if (!reset_c1_only) {
        texeditor_c0_captured = 0;
    }
    texeditor_checkpoint1_post_preamble = 0;
    texeditor_reset_big_switch_state();
}

/*
 * Hook: switch in get_next (start of external buffer token)
 */
void texeditorsrctagonswitch(void)
{
    if (iniversion) return;
    if (curinput.statefield != TEXEDITOR_TOKEN_LIST) {
        texeditor_tok_start_loc = (uint32_t)curinput.locfield;
        if (totalpages == 0 && !texeditor_c0_captured &&
            texeditor_at_big_switch && texeditor_gxt_nested_depth == 0 &&
            texeditor_in_futurelet == 0 && texeditor_exp_sp == 0 &&
            texeditor_is_worker_enabled() && texeditor_arena_is_initialized() &&
            inopen == 1 && inputptr <= inopen && scannerstatus == 0 &&
            curlevel == 1 && curgroup == 0 && condptr == TEXEDITOR_NULL &&
            !texeditor_vfs_is_aux_opened_out()) {
            if (texeditor_buffer_matches_begin_doc((int)curinput.locfield, (int)curinput.limitfield)) {
                texeditor_c0_captured = 1;
                texeditor_capture_checkpoint(0);
            }
        }
        if (totalpages == 0 && !texeditor_checkpoint1_post_preamble &&
            inopen == 1 && inputptr <= inopen && scannerstatus == 0 &&
            curlevel == 1 && curgroup == 0 && condptr == TEXEDITOR_NULL &&
            texeditor_vfs_is_aux_opened_out()) {
            texeditor_checkpoint1_post_preamble = 1;
            zeqtb[TEXEDITOR_EQTB_EVERYJOB].hh.v.RH = TEXEDITOR_NULL;
            texeditor_capture_checkpoint(1);
        }
    }
}

/*
 * Hook: new_character(f, c)
 */
void texeditorsrctagnewchar(halfword p)
{
    if (iniversion) return;
    if (texeditor_mem_src_tag == NULL) texeditor_src_tag_init();
    if (texeditor_mem_src_tag != NULL && p >= memmin && p <= memmax) {
        texeditor_mem_src_tag[p] = texeditor_cur_src_tag;
        if (texeditor_mem_role_group != NULL) {
            texeditor_mem_role_group[p] = texeditor_cur_rg();
        }
    }
}

/*
 * Hook: new_ligature(f, c, q)
 */
void texeditorsrctagnewligature(halfword p, halfword q)
{
    if (iniversion) return;
    if (texeditor_mem_src_tag == NULL) texeditor_src_tag_init();
    uint64_t tag = texeditor_cur_src_tag;
    uint64_t rg = texeditor_cur_rg();
    if (texeditor_mem_src_tag != NULL && q != TEXEDITOR_NULL && q >= memmin && q <= memmax) {
        if (texeditor_mem_src_tag[q] != 0) {
            tag = texeditor_mem_src_tag[q];
        }
        if (texeditor_mem_role_group != NULL && texeditor_mem_role_group[q] != 0) {
            rg = texeditor_mem_role_group[q];
        }
    }
    if (texeditor_mem_src_tag != NULL && p >= memmin && p <= memmax) {
        texeditor_mem_src_tag[p] = tag;
        if (texeditor_mem_role_group != NULL) {
            texeditor_mem_role_group[p] = rg;
        }
        if (p + 1 <= memmax) {
            texeditor_mem_src_tag[p + 1] = tag; /* lig_char(p) */
            if (texeditor_mem_role_group != NULL) {
                texeditor_mem_role_group[p + 1] = rg;
            }
        }
    }
}

static uint64_t texeditor_hyph_hu_tags[64];
static uint64_t texeditor_hyph_hu_rgs[64];
static uint64_t texeditor_hyph_saved_tag = 0;
static uint64_t texeditor_hyph_saved_rg = 0;
static int texeditor_hyph_saved_idx = -1;

/* Snapshot per-character tags for hu[0..hn] before hyphenate() flushes [r..hb]. */
void texeditorsrctaghyphsave(halfword ha, halfword r)
{
    memset(texeditor_hyph_hu_tags, 0, sizeof(texeditor_hyph_hu_tags));
    memset(texeditor_hyph_hu_rgs, 0, sizeof(texeditor_hyph_hu_rgs));
    texeditor_hyph_saved_idx = -1;
    if (texeditor_mem_src_tag == NULL) return;

    if (ha >= memmin && ha <= memmax) {
        texeditor_hyph_hu_tags[0] = texeditor_mem_src_tag[ha];
        if (texeditor_mem_role_group != NULL) {
            texeditor_hyph_hu_rgs[0] = texeditor_mem_role_group[ha];
        }
    }

    int idx = 1;
    halfword p = r;
    while (p != TEXEDITOR_NULL && p >= memmin && p <= memmax && idx < 64) {
        if (p >= himemmin) {
            texeditor_hyph_hu_tags[idx] = texeditor_mem_src_tag[p];
            if (texeditor_mem_role_group != NULL) {
                texeditor_hyph_hu_rgs[idx] = texeditor_mem_role_group[p];
            }
            idx++;
        } else if (zmem[p].hh.b0 == TEXEDITOR_NODE_LIGATURE) {
            uint64_t ltag = texeditor_mem_src_tag[p];
            uint64_t lrg = (texeditor_mem_role_group != NULL) ? texeditor_mem_role_group[p] : 0;
            halfword q = zmem[p + 1].hh.v.RH;
            while (q != TEXEDITOR_NULL && q >= memmin && q <= memmax && idx < 64) {
                uint64_t qtag = texeditor_mem_src_tag[q];
                uint64_t qrg = (texeditor_mem_role_group != NULL) ? texeditor_mem_role_group[q] : 0;
                texeditor_hyph_hu_tags[idx] = (qtag != 0) ? qtag : ltag;
                texeditor_hyph_hu_rgs[idx] = (qrg != 0) ? qrg : lrg;
                idx++;
                q = zmem[q].hh.v.RH;
            }
        }
        p = zmem[p].hh.v.RH;
    }
}

void texeditorsrctaghyphapply(halfword dst, integer idx)
{
    if (texeditor_mem_src_tag == NULL) return;
    if (dst < memmin || dst > memmax) return;
    if (idx < 0 || idx >= 64) return;
    texeditor_mem_src_tag[dst] = texeditor_hyph_hu_tags[idx];
    if (texeditor_mem_role_group != NULL) {
        texeditor_mem_role_group[dst] = texeditor_hyph_hu_rgs[idx];
    }
}

void texeditorsrctaghyphpushhyphen(integer idx)
{
    if (idx < 0 || idx >= 64) return;
    texeditor_hyph_saved_idx = (int)idx;
    texeditor_hyph_saved_tag = texeditor_hyph_hu_tags[idx];
    texeditor_hyph_saved_rg = texeditor_hyph_hu_rgs[idx];
    if (idx > 1) {
        uint64_t prev_tag = texeditor_hyph_hu_tags[idx - 1];
        texeditor_hyph_hu_tags[idx] = TEXEDITOR_TAG_MAKE(
            TEXEDITOR_TAG_FILE_ID(prev_tag),
            TEXEDITOR_TAG_MACRO_OFF(prev_tag),
            0
        );
        texeditor_hyph_hu_rgs[idx] = texeditor_hyph_hu_rgs[idx - 1];
    } else {
        texeditor_hyph_hu_tags[idx] = 0;
        texeditor_hyph_hu_rgs[idx] = 0;
    }
}

void texeditorsrctaghyphpophyphen(integer idx)
{
    if (texeditor_hyph_saved_idx == (int)idx && idx >= 0 && idx < 64) {
        texeditor_hyph_hu_tags[idx] = texeditor_hyph_saved_tag;
        texeditor_hyph_hu_rgs[idx] = texeditor_hyph_saved_rg;
    }
    texeditor_hyph_saved_idx = -1;
}

void texeditorsrctagcopytoken(halfword dst, halfword src)
{
    if (iniversion || texeditor_mem_src_tag == NULL) return;
    if (dst >= memmin && dst <= memmax && src >= memmin && src <= memmax &&
        texeditor_mem_src_tag[src] != 0) {
        texeditor_mem_src_tag[dst] = texeditor_mem_src_tag[src];
        if (texeditor_mem_role_group != NULL && texeditor_mem_role_group[src] != 0) {
            texeditor_mem_role_group[dst] = texeditor_mem_role_group[src];
        }
    }
}

/*
 * Check whether a token node read from a token list represents original user
 * content passed into or wrapped by an enclosing macro call (as opposed to
 * boilerplate tokens from an earlier macro definition).
 */
static inline int texeditor_is_user_token_in_frame(uint8_t idx_type,
                                                   uint16_t t_fid, uint32_t t_coff, uint32_t t_moff,
                                                   uint16_t frame_fid, uint32_t frame_moff)
{
    if (t_fid == 0) return 0;
    if (idx_type != TEXEDITOR_INDEX_MACRO) {
        return (t_coff > 0 || t_moff == 0);
    }
    return (t_fid == frame_fid && t_coff > 0 && t_coff >= frame_moff);
}

/*
 * Hook: start of get_next
 */
void texeditorsrctaggetnextstart(void)
{
    if (iniversion) return;
    if (totalpages == 0 && !texeditor_c0_captured &&
        texeditor_at_big_switch && texeditor_gxt_nested_depth == 0 &&
        texeditor_in_futurelet == 0 && texeditor_exp_sp == 0 &&
        texeditor_is_worker_enabled() && texeditor_arena_is_initialized() &&
        inopen == 1 && scannerstatus == 0 &&
        curlevel == 1 && curgroup == 0 && condptr == TEXEDITOR_NULL &&
        !texeditor_vfs_is_aux_opened_out() &&
        curinput.statefield == TEXEDITOR_TOKEN_LIST &&
        curinput.indexfield == TEXEDITOR_INDEX_BACKED_UP &&
        curinput.locfield != TEXEDITOR_NULL &&
        curinput.locfield >= memmin && curinput.locfield <= memmax &&
        inputptr == 2 &&
        inputstack[1].statefield != TEXEDITOR_TOKEN_LIST &&
        inputstack[1].indexfield == 1 &&
        texeditor_token_is_begin_cs(zmem[curinput.locfield].hh.v.LH) &&
        texeditor_buffer_matches_doc_arg((int)inputstack[1].locfield, (int)inputstack[1].limitfield)) {
        texeditor_c0_captured = 1;
        texeditor_capture_checkpoint(0);
    }
    if (curinput.statefield != TEXEDITOR_TOKEN_LIST) {
        texeditor_tok_start_loc = (uint32_t)curinput.locfield;
    } else {
        texeditor_tok_list_loc = curinput.locfield;
    }
}

/*
 * Hook: exit of get_next
 */
void texeditorsrctaggetnextend(void)
{
    if (iniversion) return;
    if (texeditor_mem_src_tag == NULL) {
        texeditor_src_tag_init();
    }
    if (curinput.statefield != TEXEDITOR_TOKEN_LIST) {
        /* Reading from external file line in buffer[] */
        if (inopen >= 1 && inopen <= maxinopen) {
            const texeditor_vfs_cursor_t *c = &texeditor_vfs_input_slots[inopen];
            if (c->active && c->vfs_file_idx >= 0) {
                uint16_t file_id = (uint16_t)(c->vfs_file_idx + 1);
                uint32_t line_start = (uint32_t)c->line_start_offset;
                uint32_t col = 0;
                if (texeditor_tok_start_loc >= (uint32_t)curinput.startfield) {
                    col = texeditor_tok_start_loc - (uint32_t)curinput.startfield;
                } else if (curinput.locfield > curinput.startfield) {
                    col = (uint32_t)(curinput.locfield - 1 - curinput.startfield);
                }
                uint32_t char_off = line_start + col;
                uint32_t macro_off = 0; /* Direct reading from source file */
                int is_cs = (curcs > 0 && curinput.locfield > (int)texeditor_tok_start_loc + 1) ? 1 : 0;
                texeditor_cur_src_tag = TEXEDITOR_TAG_MAKE_EX(file_id, macro_off, char_off, is_cs);
                if (file_id > 0 && (char_off > 0 || macro_off > 0)) {
                    texeditor_last_user_src_tag = texeditor_cur_src_tag;
                }
                if (is_cs && texeditor_in_futurelet == 0) {
                    texeditor_last_cs = curcs;
                    texeditor_last_cs_offset = char_off;
                    texeditor_last_cs_file_id = file_id;
                }
            } else {
                /* Untracked file (LaTeX class / package): clear both cur_src_tag
                 * and last_cs* so macros defined/expanded inside .sty files never
                 * inherit the preamble's \usepackage offset or file_id. */
                texeditor_cur_src_tag = 0;
                if (texeditor_in_futurelet == 0) {
                    texeditor_last_cs = 0;
                    texeditor_last_cs_offset = 0;
                    texeditor_last_cs_file_id = 0;
                }
            }
        } else {
            texeditor_cur_src_tag = 0;
            if (texeditor_in_futurelet == 0) {
                texeditor_last_cs = 0;
                texeditor_last_cs_offset = 0;
                texeditor_last_cs_file_id = 0;
            }
        }
    } else {
        /* Reading from token list */
        uint32_t macro_off = 0;
        uint16_t cur_fid = 0;
        uint32_t frame_coff = 0;
        int has_frame = 0;
        int frame = texeditor_find_macro_frame();
        if (frame > 0) {
            has_frame = 1;
            macro_off = texeditor_macro_call_stack[frame];
            cur_fid = texeditor_macro_call_fid[frame];
            frame_coff = texeditor_macro_frame_char_off[frame];
        }

        if (has_frame && cur_fid == 0) {
            /* Inside a macro invoked from an untracked file (.sty/.cls) */
            texeditor_cur_src_tag = 0;
            return;
        }

        halfword loc = texeditor_tok_list_loc;
        uint64_t ttag = 0;
        if (texeditor_mem_src_tag != NULL && loc != TEXEDITOR_NULL &&
            loc >= memmin && loc <= memmax) {
            ttag = texeditor_mem_src_tag[loc];
        }

        if (ttag != 0) {
            uint16_t t_fid = TEXEDITOR_TAG_FILE_ID(ttag);
            uint32_t t_coff = TEXEDITOR_TAG_CHAR_OFF(ttag);
            uint32_t t_moff = TEXEDITOR_TAG_MACRO_OFF(ttag);
            int t_is_cs = TEXEDITOR_TAG_IS_CS(ttag);

            if (has_frame) {
                if (texeditor_is_user_token_in_frame(curinput.indexfield, t_fid, t_coff, t_moff, cur_fid, macro_off)) {
                    texeditor_cur_src_tag = TEXEDITOR_TAG_MAKE_EX(t_fid, macro_off, t_coff, t_is_cs);
                } else {
                    texeditor_cur_src_tag = TEXEDITOR_TAG_MAKE_EX(cur_fid, macro_off, frame_coff, 0);
                }
            } else {
                if (t_fid > 0) {
                    texeditor_cur_src_tag = ttag;
                } else {
                    texeditor_cur_src_tag = 0;
                }
            }
        } else if (has_frame) {
            texeditor_cur_src_tag = TEXEDITOR_TAG_MAKE_EX(cur_fid, macro_off, frame_coff, 0);
        } else {
            texeditor_cur_src_tag = 0;
        }
        if (texeditor_cur_src_tag != 0 &&
            TEXEDITOR_TAG_FILE_ID(texeditor_cur_src_tag) > 0 &&
            (TEXEDITOR_TAG_CHAR_OFF(texeditor_cur_src_tag) > 0 ||
             TEXEDITOR_TAG_MACRO_OFF(texeditor_cur_src_tag) > 0)) {
            texeditor_last_user_src_tag = texeditor_cur_src_tag;
        }
    }
}

/*
 * Hook: macro_call invocation (before the parameters are scanned).
 * Determines the call-site offset / file of the macro about to be expanded:
 *   - called straight from a source file : the control sequence just read;
 *   - passed as a user token inside #1   : that user token's exact location;
 *   - called from another macro's body   : inherit that macro's call site, so
 *     every glyph a nested expansion produces points at what the USER typed.
 */
void texeditorsrctagmacrocall(void)
{
    if (iniversion) return;
    uint32_t off = texeditor_last_cs_offset;
    uint16_t fid = texeditor_last_cs_file_id;
    uint32_t coff_for_frame = 0;
    if (curinput.statefield != TEXEDITOR_TOKEN_LIST) {
        if (texeditor_cur_src_tag != 0 &&
            !TEXEDITOR_TAG_IS_CS(texeditor_cur_src_tag) &&
            TEXEDITOR_TAG_CHAR_OFF(texeditor_cur_src_tag) > 0) {
            fid = TEXEDITOR_TAG_FILE_ID(texeditor_cur_src_tag);
            coff_for_frame = TEXEDITOR_TAG_CHAR_OFF(texeditor_cur_src_tag);
            off = (texeditor_last_cs_file_id == fid && texeditor_last_cs_offset > 0)
                      ? texeditor_last_cs_offset
                      : coff_for_frame;
        }
    } else {
        uint16_t t_fid = TEXEDITOR_TAG_FILE_ID(texeditor_cur_src_tag);
        uint32_t t_coff = TEXEDITOR_TAG_CHAR_OFF(texeditor_cur_src_tag);
        uint32_t t_moff = TEXEDITOR_TAG_MACRO_OFF(texeditor_cur_src_tag);
        int t_is_cs = TEXEDITOR_TAG_IS_CS(texeditor_cur_src_tag);
        int frame = texeditor_find_macro_frame();
        if (frame > 0) {
            uint16_t f_fid = texeditor_macro_call_fid[frame];
            uint32_t f_off = texeditor_macro_call_stack[frame];
            uint32_t f_coff = texeditor_macro_frame_char_off[frame];
            if (texeditor_is_user_token_in_frame(curinput.indexfield, t_fid, t_coff, t_moff, f_fid, f_off)) {
                fid = t_fid;
                if (t_is_cs) {
                    off = t_coff;
                    coff_for_frame = 0;
                } else {
                    off = (f_off > 0) ? f_off : t_moff;
                    coff_for_frame = t_coff;
                }
            } else {
                fid = f_fid;
                off = f_off;
                coff_for_frame = f_coff;
            }
        } else if (t_fid > 0 && t_coff > 0) {
            fid = t_fid;
            if (t_is_cs) {
                off = t_coff;
                coff_for_frame = 0;
            } else {
                off = (t_moff > 0) ? t_moff : t_coff;
                coff_for_frame = t_coff;
            }
        } else if (t_fid > 0 && t_moff > 0) {
            fid = t_fid;
            off = t_moff;
            coff_for_frame = 0;
        }
    }
    texeditor_pending_macro_off = off;
    texeditor_pending_macro_fid = fid;
    texeditor_pending_macro_char_off = coff_for_frame;
    texeditor_pending_macro_active = 1;
}

/*
 * Hook: the macro body has just been pushed on the input stack (top level =
 * inputptr). Register the pending call site for that level.
 */
void texeditorsrctagmacroframe(void)
{
    if (iniversion) return;
    if (inputptr >= 1 && inputptr < TEXEDITOR_MAX_IN_STACK) {
        texeditor_macro_call_stack[inputptr] = texeditor_pending_macro_off;
        texeditor_macro_call_fid[inputptr] = texeditor_pending_macro_fid;
        texeditor_macro_frame_char_off[inputptr] = texeditor_pending_macro_char_off;
        texeditor_macro_frame_start[inputptr] = curinput.startfield;
        texeditor_macro_frame_active[inputptr] = texeditor_pending_macro_active;
        if (texeditor_pending_macro_active) {
            texeditor_push_active_macro_frame(inputptr);
        }
    }
    texeditor_pending_macro_active = 0;
}

static void texeditor_save_lookahead(int sp, uint64_t *tags, uint16_t *fids, uint32_t *offs, uint32_t *coffs, uint8_t *actives)
{
    if (sp >= TEXEDITOR_LOOKAHEAD_STACK) return;
    uint64_t tag = texeditor_cur_src_tag;
    uint16_t fid = 0;
    uint32_t off = 0;
    uint32_t coff = 0;
    uint8_t active = 0;
    if (curinput.statefield == TEXEDITOR_TOKEN_LIST) {
        uint16_t t_fid = TEXEDITOR_TAG_FILE_ID(tag);
        uint32_t t_coff = TEXEDITOR_TAG_CHAR_OFF(tag);
        uint32_t t_moff = TEXEDITOR_TAG_MACRO_OFF(tag);
        int frame = texeditor_find_macro_frame();
        if (frame > 0) {
            uint16_t f_fid = texeditor_macro_call_fid[frame];
            uint32_t f_off = texeditor_macro_call_stack[frame];
            uint32_t f_coff = texeditor_macro_frame_char_off[frame];
            if (texeditor_is_user_token_in_frame(curinput.indexfield, t_fid, t_coff, t_moff, f_fid, f_off)) {
                active = 0;
            } else {
                fid = f_fid;
                off = f_off;
                coff = f_coff;
                active = 1;
            }
        } else if (t_fid > 0 && t_coff == 0 && t_moff > 0) {
            fid = t_fid;
            off = t_moff;
            active = 1;
        }
    }
    tags[sp] = tag;
    fids[sp] = fid;
    offs[sp] = off;
    coffs[sp] = coff;
    actives[sp] = active;
}

static void texeditor_restore_lookahead(int sp, const uint64_t *tags, const uint16_t *fids, const uint32_t *offs, const uint32_t *coffs, const uint8_t *actives)
{
    if (sp >= TEXEDITOR_LOOKAHEAD_STACK) return;
    uint64_t tag = tags[sp];
    texeditor_cur_src_tag = tag;
    if (texeditor_mem_src_tag != NULL &&
        curinput.startfield >= memmin && curinput.startfield <= memmax) {
        texeditor_mem_src_tag[curinput.startfield] = tag;
    }
    if (actives[sp] && inputptr >= 1 && inputptr < TEXEDITOR_MAX_IN_STACK &&
        curinput.statefield == TEXEDITOR_TOKEN_LIST && curinput.indexfield == TEXEDITOR_INDEX_BACKED_UP) {
        texeditor_macro_call_stack[inputptr] = offs[sp];
        texeditor_macro_call_fid[inputptr] = fids[sp];
        texeditor_macro_frame_char_off[inputptr] = coffs[sp];
        texeditor_macro_frame_start[inputptr] = curinput.startfield;
        texeditor_macro_frame_active[inputptr] = 1;
        texeditor_push_active_macro_frame(inputptr);
    }
}

void texeditorsrctagfutureletbegin(void)
{
    if (iniversion) return;
    texeditor_in_futurelet++;
    texeditor_save_lookahead(texeditor_fl_sp, texeditor_fl_tag, texeditor_fl_fid, texeditor_fl_off, texeditor_fl_coff, texeditor_fl_active);
    texeditor_fl_sp++;
}

void texeditorsrctagfutureletend(void)
{
    if (iniversion) return;
    if (texeditor_in_futurelet > 0) texeditor_in_futurelet--;
    if (texeditor_fl_sp > 0) {
        texeditor_fl_sp--;
        texeditor_restore_lookahead(texeditor_fl_sp, texeditor_fl_tag, texeditor_fl_fid, texeditor_fl_off, texeditor_fl_coff, texeditor_fl_active);
    }
}

void texeditorsrctagexpbegin(void)
{
    if (iniversion) return;
    texeditor_save_lookahead(texeditor_exp_sp, texeditor_exp_tag, texeditor_exp_fid, texeditor_exp_off, texeditor_exp_coff, texeditor_exp_active);
    texeditor_exp_sp++;
}

void texeditorsrctagexpend(void)
{
    if (iniversion) return;
    if (texeditor_exp_sp > 0) {
        texeditor_exp_sp--;
        texeditor_restore_lookahead(texeditor_exp_sp, texeditor_exp_tag, texeditor_exp_fid, texeditor_exp_off, texeditor_exp_coff, texeditor_exp_active);
    }
}

void texeditormathnextrole(integer role)
{
    if (iniversion) return;
    texeditor_next_clean_role = (uint8_t)role;
}

void texeditorsrctagmlistbegin(void)
{
    if (iniversion) return;
    texeditor_mlist_depth++;
    if (texeditor_mlist_depth == 1) {
        texeditor_cur_role = TEXEDITOR_ROLE_NUCLEUS;
        texeditor_cur_group_id = 0;
    }
}

void texeditorsrctagmlistend(void)
{
    if (iniversion) return;
    if (texeditor_mlist_depth > 0) {
        texeditor_mlist_depth--;
        if (texeditor_mlist_depth == 0) {
            texeditor_cur_role = TEXEDITOR_ROLE_NONE;
            texeditor_cur_group_id = 0;
        }
    }
}

/*
 * Propagate math role & group_id into sub_box children (e.g. \_ inside \mathrm)
 * that were built in restricted horizontal mode before mlist_to_hlist ran.
 */
static void texeditor_tag_subbox_role(halfword p, uint64_t rg, int depth)
{
    if (texeditor_mem_role_group == NULL || depth > 16) return;
    int steps = 0;
    while (p != TEXEDITOR_NULL && p >= memmin && p <= memmax && steps++ < 512) {
        if (p >= himemmin) {
            if (TEXEDITOR_RG_ROLE(texeditor_mem_role_group[p]) == 0) {
                texeditor_mem_role_group[p] = rg;
            }
            p = zmem[p].hh.v.RH;
        } else {
            quarterword t = zmem[p].hh.b0;
            if (t == 0 || t == 1) {
                texeditor_tag_subbox_role(zmem[p + 5].hh.v.RH, rg, depth + 1);
            } else if (t == 2) {
                if (TEXEDITOR_RG_ROLE(texeditor_mem_role_group[p]) == 0) {
                    texeditor_mem_role_group[p] = rg;
                }
            } else if (t == 6) {
                if (TEXEDITOR_RG_ROLE(texeditor_mem_role_group[p]) == 0) {
                    texeditor_mem_role_group[p] = rg;
                }
                if (p + 1 <= memmax && TEXEDITOR_RG_ROLE(texeditor_mem_role_group[p + 1]) == 0) {
                    texeditor_mem_role_group[p + 1] = rg;
                }
            }
            p = zmem[p].hh.v.RH;
        }
    }
}

/*
 * Hook: mlist_to_hlist entry on noad q
 *
 * Every glyph / rule produced while converting noad q inherits cur_src_tag
 * and math semantic (role, group_id).
 */
void texeditorsrctagmlistenter(halfword q)
{
    if (iniversion) return;
    if (texeditor_mem_src_tag != NULL && q != TEXEDITOR_NULL && q >= memmin && q <= memmax) {
        uint64_t tag = texeditor_mem_src_tag[q];
        if (q < himemmin && q + 1 <= memmax) {
            int t = (int)zmem[q].hh.b0;
            /* ord_noad=16 .. vcenter_noad=29, except fraction_noad=25 */
            if (t >= 16 && t <= 29 && t != 25 && texeditor_mem_src_tag[q + 1] != 0) {
                tag = texeditor_mem_src_tag[q + 1];
            }
        }
        if (tag != 0) {
            texeditor_cur_src_tag = tag;
        }
    }
    if (q != TEXEDITOR_NULL && q >= memmin && q < himemmin) {
        int t = (int)zmem[q].hh.b0;
        uint8_t box_role = TEXEDITOR_ROLE_NUCLEUS;
        uint32_t box_gid = 0;
        if (texeditor_clean_box_sp > 0 && texeditor_clean_box_sp <= TEXEDITOR_CLEAN_BOX_STACK) {
            box_role = texeditor_clean_box_stack[texeditor_clean_box_sp - 1].box_role;
            box_gid = texeditor_clean_box_stack[texeditor_clean_box_sp - 1].box_group_id;
        }
        if (t == 25) { /* fraction_noad */
            texeditor_cur_role = TEXEDITOR_ROLE_BAR;
            texeditor_cur_group_id = texeditor_next_group_id++;
        } else if (t == 24) { /* radical_noad */
            texeditor_cur_role = TEXEDITOR_ROLE_RADICAL;
            texeditor_cur_group_id = (box_gid != 0) ? box_gid : texeditor_next_group_id++;
        } else if (t == 17) { /* op_noad */
            texeditor_cur_role = TEXEDITOR_ROLE_OP;
            texeditor_cur_group_id = box_gid;
        } else if (t == 30 || t == 31) { /* left_noad, right_noad */
            texeditor_cur_role = TEXEDITOR_ROLE_DELIM;
            texeditor_cur_group_id = box_gid;
        } else if ((t == 20 || t == 21) && box_role == TEXEDITOR_ROLE_NUCLEUS) { /* open_noad, close_noad */
            texeditor_cur_role = TEXEDITOR_ROLE_DELIM;
            texeditor_cur_group_id = box_gid;
        } else if (t >= 16 && t <= 29) {
            texeditor_cur_role = box_role;
            texeditor_cur_group_id = box_gid;
        }
        if (t >= 16 && t <= 29 && t != 25) {
            if (q + 1 <= memmax && zmem[q + 1].hh.v.RH == 2) {
                texeditor_tag_subbox_role(zmem[q + 1].hh.v.LH, texeditor_cur_rg(), 0);
            }
            if (q + 2 <= memmax && zmem[q + 2].hh.v.RH == 2) {
                texeditor_tag_subbox_role(zmem[q + 2].hh.v.LH,
                    TEXEDITOR_RG_MAKE(TEXEDITOR_ROLE_SUB, texeditor_cur_group_id), 0);
            }
            if (q + 3 <= memmax && zmem[q + 3].hh.v.RH == 2) {
                texeditor_tag_subbox_role(zmem[q + 3].hh.v.LH,
                    TEXEDITOR_RG_MAKE(TEXEDITOR_ROLE_SUP, texeditor_cur_group_id), 0);
            }
        }
    }
}

/*
 * Hook: a math noad field word p has just been filled from the current token.
 */
void texeditorsrctagfield(halfword p)
{
    if (iniversion) return;
    if (texeditor_mem_src_tag == NULL) texeditor_src_tag_init();
    if (texeditor_mem_src_tag != NULL && p >= memmin && p <= memmax) {
        texeditor_mem_src_tag[p] = texeditor_cur_src_tag;
        if (texeditor_mem_role_group != NULL) {
            texeditor_mem_role_group[p] = texeditor_cur_rg();
        }
    }
}

/*
 * Hook: a math noad field word was copied (dst := src): copy its tag too.
 */
void texeditorsrctagcopyfield(halfword dst, halfword src)
{
    if (iniversion || texeditor_mem_src_tag == NULL) return;
    if (dst >= memmin && dst <= memmax && src >= memmin && src <= memmax) {
        texeditor_mem_src_tag[dst] = texeditor_mem_src_tag[src];
        if (texeditor_mem_role_group != NULL) {
            texeditor_mem_role_group[dst] = texeditor_mem_role_group[src];
        }
    }
}

/*
 * Hooks around clean_box: save and restore (cur_src_tag, role, group_id).
 */
void texeditorsrctagcleanboxbegin(void)
{
    if (iniversion) return;
    uint8_t base_role = texeditor_cur_role;
    uint32_t base_gid = texeditor_cur_group_id;
    if (texeditor_next_clean_role != TEXEDITOR_ROLE_NONE) {
        base_role = texeditor_next_clean_role;
        texeditor_next_clean_role = TEXEDITOR_ROLE_NONE;
    } else if (base_role == TEXEDITOR_ROLE_BAR ||
               base_role == TEXEDITOR_ROLE_RADICAL ||
               base_role == TEXEDITOR_ROLE_OP ||
               base_role == TEXEDITOR_ROLE_DELIM ||
               base_role == TEXEDITOR_ROLE_NONE) {
        base_role = TEXEDITOR_ROLE_NUCLEUS;
    }
    if (texeditor_clean_box_sp < TEXEDITOR_CLEAN_BOX_STACK) {
        texeditor_clean_box_stack[texeditor_clean_box_sp].src_tag = texeditor_cur_src_tag;
        texeditor_clean_box_stack[texeditor_clean_box_sp].role = texeditor_cur_role;
        texeditor_clean_box_stack[texeditor_clean_box_sp].group_id = texeditor_cur_group_id;
        texeditor_clean_box_stack[texeditor_clean_box_sp].box_role = base_role;
        texeditor_clean_box_stack[texeditor_clean_box_sp].box_group_id = base_gid;
    }
    texeditor_clean_box_sp++;
    texeditor_cur_role = base_role;
    texeditor_cur_group_id = base_gid;
}

void texeditorsrctagcleanboxend(void)
{
    if (iniversion) return;
    if (texeditor_clean_box_sp > 0) {
        texeditor_clean_box_sp--;
        if (texeditor_clean_box_sp < TEXEDITOR_CLEAN_BOX_STACK) {
            texeditor_cur_src_tag = texeditor_clean_box_stack[texeditor_clean_box_sp].src_tag;
            texeditor_cur_role = texeditor_clean_box_stack[texeditor_clean_box_sp].role;
            texeditor_cur_group_id = texeditor_clean_box_stack[texeditor_clean_box_sp].group_id;
        }
    }
}

static uint64_t texeditor_find_first_list_tag(halfword p, int depth)
{
    if (texeditor_mem_src_tag == NULL || depth > 4) return 0;
    int steps = 0;
    while (p != TEXEDITOR_NULL && steps < 256) {
        steps++;
        if (p < memmin || p > memmax) break;
        uint64_t tag = texeditor_mem_src_tag[p];
        if (tag != 0 && TEXEDITOR_TAG_FILE_ID(tag) > 0 &&
            (TEXEDITOR_TAG_CHAR_OFF(tag) > 0 || TEXEDITOR_TAG_MACRO_OFF(tag) > 0)) {
            return tag;
        }
        if (p < himemmin) {
            quarterword t = zmem[p].hh.b0;
            if (t == 0 || t == 1) { /* hlist_node or vlist_node */
                uint64_t sub = texeditor_find_first_list_tag(zmem[p + 5].hh.v.RH, depth + 1);
                if (sub != 0) return sub;
            }
        }
        p = zmem[p].hh.v.RH;
    }
    return 0;
}

void texeditorsrctagalignpush(void)
{
    if (iniversion) return;
    uint32_t aid = texeditor_next_align_id++;
    if (aid == 0 || aid >= 0x800000U) {
        texeditor_next_align_id = 1;
        aid = texeditor_next_align_id++;
    }
    if (texeditor_align_id_sp < TEXEDITOR_ALIGN_ID_STACK) {
        texeditor_align_id_stack[texeditor_align_id_sp++] = aid;
    }
}

void texeditorsrctagalignpop(void)
{
    if (iniversion) return;
    if (texeditor_align_id_sp > 0) {
        texeditor_align_id_sp--;
    }
}

void texeditorsrctagaligncell(halfword u)
{
    if (iniversion || u == TEXEDITOR_NULL || u < memmin || u > memmax) return;
    if (texeditor_mem_src_tag == NULL) texeditor_src_tag_init();
    if (texeditor_mem_src_tag == NULL || texeditor_mem_role_group == NULL) return;

    uint64_t cell_tag = texeditor_find_first_list_tag(zmem[u + 5].hh.v.RH, 0);
    if (cell_tag == 0) {
        if (texeditor_cur_src_tag != 0 &&
            TEXEDITOR_TAG_FILE_ID(texeditor_cur_src_tag) > 0 &&
            (TEXEDITOR_TAG_CHAR_OFF(texeditor_cur_src_tag) > 0 ||
             TEXEDITOR_TAG_MACRO_OFF(texeditor_cur_src_tag) > 0)) {
            cell_tag = texeditor_cur_src_tag;
        } else {
            cell_tag = texeditor_last_user_src_tag;
        }
    }
    uint32_t aid = (texeditor_align_id_sp > 0)
        ? texeditor_align_id_stack[texeditor_align_id_sp - 1]
        : (0x800000U | ((uint32_t)alignptr & 0x7FFFFFU));
    texeditor_mem_src_tag[u] = cell_tag;
    texeditor_mem_role_group[u] = TEXEDITOR_RG_MAKE_EX(TEXEDITOR_ROLE_CELL, ++texeditor_next_group_id, aid);
}
