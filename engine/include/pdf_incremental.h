/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 Yufeng Shen */
/*
 * pdf_incremental.h — Virtual in-memory PDF stream (mem_pdf),
 * per-page/per-font delta capture, Single Merged %%EOF incremental assembler,
 * and structural/PGF divergence detection for TeXEditor.
 *
 * All virtual PDF behavior is strictly gated behind texeditor_is_pdf_mode()
 * (TEXEDITOR_WORKER=1 && TEXEDITOR_PDF_MODE=1). When inactive, stock pdftex
 * disk PDF output and headless display-list tests operate unchanged.
 */

#ifndef TEXEDITOR_PDF_INCREMENTAL_H
#define TEXEDITOR_PDF_INCREMENTAL_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Note: Web2C headers use `integer` and `longinteger`, already typedef'd
 * before `pdf_incremental.h` is included from `ptexlib.h`. */

/* Mode & Stream Interception Queries */
int texeditor_is_pdf_mode(void);
int texeditorispdfmode(void);
int texeditor_pdf_in_delta_mode(void);
int texeditorpdfindeltamode(void);
int texeditor_pdf_should_intercept(void);
int texeditor_pdf_is_stream_intercepted(FILE *stream);
FILE *texeditor_pdf_get_sentinel(void);

/* WEB-callable aliases (underscore-stripped in tangle via pdftex.defines) */
void texeditor_pdf_on_ensure_open(void);
void texeditorpdfonensureopen(void);
void texeditor_pdf_on_remove_file(void);
void texeditor_pdf_record_obj(integer obj_id, longinteger rel_offset);
void texeditorpdfrecordobj(integer obj_id, longinteger rel_offset);
integer texeditor_pdf_get_page_obj_id(integer page_num);
integer texeditorpdfgetpageobjid(integer page_num);
void texeditor_pdf_set_page_obj_id(integer page_num, integer obj_id);
void texeditorpdfsetpageobjid(integer page_num, integer obj_id);
integer texeditor_pdf_get_page_parent_id(integer page_num);
integer texeditorpdfgetpageparentid(integer page_num);
void texeditor_pdf_set_page_parent_id(integer page_num, integer parent_obj_id);
void texeditorpdfsetpageparentid(integer page_num, integer parent_obj_id);
void texeditor_after_finish_pdf(integer root_obj, longinteger startxref_off, integer max_sys_obj);
void texeditorafterfinishpdf(integer root_obj, longinteger startxref_off, integer max_sys_obj);

/* PDF Buffer I/O Redirection (ptexlib.h + utils.c) */
size_t texeditor_pdf_write(const void *ptr, size_t len);
void texeditor_pdf_write_stream_length(longinteger length, longinteger offset);

/* Base PDF Lifecycle */
void texeditor_pdf_prepare_full_rebuild(void);
void texeditor_pdf_rewind_to(size_t pdf_gone_pos);
size_t texeditor_pdf_get_mem_len(void);
int texeditor_pdf_has_base(void);
const char *texeditor_pdf_get_base_path(void);
size_t texeditor_pdf_get_base_len(void);
int texeditor_pdf_get_rev(void);
int texeditor_pdf_get_base_total_pages(void);
int texeditor_pdf_get_lowest_active_delta_page(void);
void texeditor_pdf_emit_base_ready_event(int invalidate_from_page);
void texeditor_pdf_cleanup_temp_files(void);
void texeditor_pdf_set_discard_mode(int enabled);

/* Phase 2: Per-Page Delta Capture & Single Merged %%EOF Assembler */
void texeditor_pdf_begin_page_delta(int rollback_page, int target_page);
int texeditor_pdf_on_shipout_delta_page(int shipped_page);
void texeditor_pdf_abort_current_delta(void);
void texeditor_pdf_finish_delta_and_emit_fonts(int target_page);
int texeditor_pdf_assemble_merged_delta(const uint8_t **out_bytes, size_t *out_len);
int texeditor_pdf_write_delta_payload_for_ipc(char **out_b64, const char **out_path, size_t *out_byte_len);

int texeditor_pdf_last_edit_needs_c0_rebuild(void);
int texeditor_pdf_last_edit_page_count_mismatch(void);
void texeditor_pdf_mark_page_count_mismatch(void);
void texeditor_pdf_reset_last_edit_flags(void);
void texeditor_pdf_reset_all_c_heaps_and_trees(void);

/* Binary zero-copy PDF buffer accessors (for WebAssembly host) */
const uint8_t *texeditor_wasm_get_base_pdf_ptr(void);
size_t texeditor_wasm_get_base_pdf_len(void);
const uint8_t *texeditor_wasm_get_delta_pdf_ptr(void);
size_t texeditor_wasm_get_delta_pdf_len(void);

/* Helpers implemented in tracked pdftexdir C/C++ files */
void texeditor_reset_pdf_font_trees(void);
int  texeditor_has_pending_font_trees(void);
void texeditor_reset_pdf_encodings(void);
int  texeditor_has_pending_encodings(void);
void texeditor_reset_subset_tags(void);
void texeditor_reset_writezip(void);
void texeditor_reset_png_state(void);
integer texeditor_ensure_png_transparent_group(void);
void texeditor_reset_epdf_objs(void);

#ifdef __cplusplus
}
#endif

#endif /* TEXEDITOR_PDF_INCREMENTAL_H */
