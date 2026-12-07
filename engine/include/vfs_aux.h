/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 Yufeng Shen */
/*
 * vfs_aux.h — Milestone 2 In-Memory Virtual File System (VFS),
 * Partitioned .aux/.toc/.out Manager, and Image Bounding-Box Cache.
 *
 * Included by ptexlib.h and engine/src/vfs_aux.c.
 */

#ifndef TEXEDITOR_VFS_AUX_H
#define TEXEDITOR_VFS_AUX_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Virtual image handle offset so cached image handles never collide with writeimg.c indices */
#define TEXEDITOR_VIRT_IMG_BASE 100000

/*
 * ============================================================================
 * 1. In-Memory .tex VFS & O(1) Cursor API
 * ============================================================================
 */

/* Register or overwrite an in-memory file in the VFS (returns VFS file index >= 0, or -1 on error) */
int texeditor_vfs_set_file(const char *name, const uint8_t *data, size_t len);

/* Splice/patch bytes in an existing VFS file buffer in-place (for incremental editor deltas) */
int texeditor_vfs_patch_file(int vfs_file_idx, size_t offset, size_t delete_len,
                             const uint8_t *insert_data, size_t insert_len);

/* Replace all occurrences of old_str with new_str in a VFS file buffer (returns replacement count) */
int texeditor_vfs_replace_text(int vfs_file_idx, const char *old_str, const char *new_str);

/* Apply in-memory replacements from TEXEDITOR_VFS_REPLACE environment variable */
void texeditor_vfs_apply_replacements(void);

/* Look up a VFS file index by name (returns >= 0 if found, -1 otherwise) */
int texeditor_vfs_find_file(const char *name);
int texeditor_vfs_is_aux_opened_out(void);
const char *texeditor_basename(const char *path);

#ifndef TEXEDITOR_MAX_IN_OPEN
#define TEXEDITOR_MAX_IN_OPEN        128
#endif
#ifndef TEXEDITOR_MAX_READ_SLOTS
#define TEXEDITOR_MAX_READ_SLOTS     16
#endif

/* Per-slot cursor bound to inputfile[1..maxinopen] or readfile[0..15] */
typedef struct {
    uint32_t magic;
    int active;
    int is_readfile;
    int slot_index;
    int vfs_file_idx;
    size_t byte_offset;
    size_t line_start_offset;
} texeditor_vfs_cursor_t;

/* Save/restore entire VFS slot state for checkpoints */
void texeditor_vfs_save_slots(texeditor_vfs_cursor_t in_slots[TEXEDITOR_MAX_IN_OPEN],
                              texeditor_vfs_cursor_t rd_slots[TEXEDITOR_MAX_READ_SLOTS]);
void texeditor_vfs_restore_slots(const texeditor_vfs_cursor_t in_slots[TEXEDITOR_MAX_IN_OPEN],
                                 const texeditor_vfs_cursor_t rd_slots[TEXEDITOR_MAX_READ_SLOTS]);

/* Query and rewind/seek the byte_offset cursor forTeX's inputfile[slot] in O(1) time */
size_t texeditor_vfs_get_byte_offset(int input_slot);
size_t texeditor_vfs_get_line_start_offset(int input_slot);
int texeditor_vfs_seek_slot(int input_slot, size_t byte_offset);
int texeditor_vfs_has_more_input(void);

/*
 * ============================================================================
 * 2. Partitioned .aux / .toc / .out Manager & Convergence API
 * ============================================================================
 */

/* Returns 1 if aux_writes[page_num] == old_aux_writes[page_num] for Page P (1-based), 0 if changed */
int texeditor_aux_page_converged(int page_num);

/* Returns 1 if all shipped pages 1..total_pages converged in this pass, 0 if any page changed */
int texeditor_aux_all_converged(void);

/* Finalize all open auxiliary streams (.aux/.toc/.out) in memory */
void texeditor_vfs_finalize_all_aux(void);

/* Snapshot committed .aux/.toc/.out baseline for incremental convergence & C_0 rebuilds */
void texeditor_vfs_commit_aux_baseline(void);

/* Prepare virtual aux streams for an in-process C_0 fixed-point rebuild pass */
void texeditor_vfs_prepare_c0_pass(void);

/* Returns 1 if any aux/imm writes changed across pages 0..max_pages vs committed baseline */
int texeditor_vfs_any_aux_changed_full_pass(int max_pages);

/* Reset virtual image group refs before a clean full PDF pass */
void texeditor_vfs_reset_image_groups(void);

/* In worker mode, re-exec with carried in-memory .aux/.toc/.out state until converged */
void texeditor_worker_reexec_if_needed(void);

/* Inspect the delayed \write bytes captured during ship_out of Page P (for main .aux stream) */
const uint8_t *texeditor_aux_get_page_writes(int page_num, size_t *out_len);

/* Inspect or pre-populate the read_snapshot for an auxiliary file (.aux, .toc, .out) */
const uint8_t *texeditor_aux_get_read_snapshot(const char *name, size_t *out_len);
int texeditor_aux_set_read_snapshot(const char *name, const uint8_t *data, size_t len);

/*
 * ============================================================================
 * 3. Image Bounding-Box Cache API
 * ============================================================================
 */

typedef struct {
    char req_name[512];
    char page_name[128];
    integer page_num;
    integer pagebox;
    integer width;          /* raw width stored in image_entry */
    integer height;         /* raw height stored in image_entry */
    scaled width_sp;        /* natural TeX width in scaled points (sp) */
    scaled height_sp;       /* natural TeX height in scaled points (sp) */
    scaled depth_sp;        /* natural TeX depth in scaled points (sp) */
    integer x_res;
    integer y_res;
    integer rotate;
    integer num_pages;      /* page_count */
    integer color_depth;
    integer color_type;
    boolean is_pdf;
    boolean is_png;
    integer orig_x;
    integer orig_y;
    integer group_ref;
    int has_png_group;
    int hit_count;
} texeditor_img_cache_entry_t;

/* Pre-register or look up cached image bounding-box metadata */
int texeditor_img_cache_register(const texeditor_img_cache_entry_t *entry);
const texeditor_img_cache_entry_t *texeditor_img_cache_lookup(
    const char *req_name, integer page_num, const char *page_name, integer pagebox);
int texeditor_img_cache_get_hits(void);
int texeditor_img_cache_get_misses(void);

typedef struct texeditor_aux_snapshot texeditor_aux_snapshot_t;
texeditor_aux_snapshot_t *texeditor_vfs_save_aux_state(texeditor_aux_snapshot_t *reuse, int totalpages_val);
void texeditor_vfs_restore_aux_state(const texeditor_aux_snapshot_t *snap, int totalpages_val);
void texeditor_vfs_free_aux_snapshot(texeditor_aux_snapshot_t *snap);

/*
 * ============================================================================
 * 4. Engine Lifecycle Hooks (called from profiler.c / utils.c)
 * ============================================================================
 */

/* Capture original argv before topenin() clears argc */
void texeditor_vfs_set_exec_args(int ac, char **av);

void texeditor_vfs_on_start(void);
void texeditor_vfs_on_shipout_begin(boolean shipping_page);
void texeditor_vfs_on_shipout_end(boolean shipping_page);
void texeditor_vfs_on_after_output(void);
void texeditor_vfs_on_finish(void);

/*
 * ============================================================================
 * 5. Web2C & writeimg.c Interception Functions
 * ============================================================================
 */

boolean texeditor_vfs_open_in(alphafile *f_ptr, integer fmt);
boolean texeditor_vfs_open_out(alphafile *f_ptr);
void texeditor_vfs_close(alphafile f);
boolean texeditor_vfs_input_ln(alphafile f, boolean bypass_eoln);
int texeditor_vfs_putc(int c, FILE *f);

void texeditor_vfs_getfilesize(integer s);
void texeditor_vfs_getfilemoddate(integer s);
void texeditor_vfs_getmd5sum(strnumber s, boolean file);
void texeditor_vfs_getfiledump(strnumber s, integer offset, integer length);

integer texeditor_vfs_readimage(strnumber s, integer page_num, strnumber page_name,
                                integer colorspace, integer pagebox,
                                integer pdfmajorversion, integer pdfminorversion,
                                integer pdfinclusionerrorlevel);
void texeditor_vfs_writeimage(integer img);
void texeditor_vfs_deleteimage(integer img);
integer texeditor_vfs_imagewidth(integer img);
integer texeditor_vfs_imageheight(integer img);
integer texeditor_vfs_imagerotate(integer img);
integer texeditor_vfs_imagexres(integer img);
integer texeditor_vfs_imageyres(integer img);
integer texeditor_vfs_imagepages(integer img);
integer texeditor_vfs_imagecolordepth(integer img);
boolean texeditor_vfs_ispdfimage(integer img);
boolean texeditor_vfs_ispngimage(integer img);
integer texeditor_vfs_epdforigx(integer img);
integer texeditor_vfs_epdforigy(integer img);
integer texeditor_vfs_getimagegroupref(integer img);
void texeditor_vfs_setimagegroupref(integer img, integer value);
void texeditor_vfs_updateimageprocset(integer img);

#ifdef __cplusplus
}
#endif

#endif /* TEXEDITOR_VFS_AUX_H */
