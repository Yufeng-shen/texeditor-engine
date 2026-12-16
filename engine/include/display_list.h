/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 Yufeng Shen */
#ifndef TEXEDITOR_DISPLAY_LIST_H
#define TEXEDITOR_DISPLAY_LIST_H

#include <stdint.h>
#include <stddef.h>

#define TEXEDITOR_TAG_CS_BIT          (1ULL << 63)

#define TEXEDITOR_TAG_MAKE(file_id, macro_off, char_off) \
    (((uint64_t)((file_id) & 0x7FFFULL) << 48) | \
     ((uint64_t)((macro_off) & 0xFFFFFFULL) << 24) | \
     ((uint64_t)((char_off) & 0xFFFFFFULL)))

#define TEXEDITOR_TAG_MAKE_EX(file_id, macro_off, char_off, is_cs) \
    (TEXEDITOR_TAG_MAKE(file_id, macro_off, char_off) | ((is_cs) ? TEXEDITOR_TAG_CS_BIT : 0ULL))

#define TEXEDITOR_TAG_IS_CS(tag)      ((int)(((tag) >> 63) & 1ULL))
#define TEXEDITOR_TAG_FILE_ID(tag)    ((uint16_t)(((tag) >> 48) & 0x7FFFULL))
#define TEXEDITOR_TAG_MACRO_OFF(tag)  ((uint32_t)(((tag) >> 24) & 0xFFFFFFULL))
#define TEXEDITOR_TAG_CHAR_OFF(tag)   ((uint32_t)((tag) & 0xFFFFFFULL))

typedef enum {
    TEXEDITOR_ROLE_NONE = 0,
    TEXEDITOR_ROLE_NUCLEUS = 1,
    TEXEDITOR_ROLE_SUP = 2,
    TEXEDITOR_ROLE_SUB = 3,
    TEXEDITOR_ROLE_NUM = 4,
    TEXEDITOR_ROLE_DEN = 5,
    TEXEDITOR_ROLE_BAR = 6,
    TEXEDITOR_ROLE_RADICAL = 7,
    TEXEDITOR_ROLE_LIMIT_UP = 8,
    TEXEDITOR_ROLE_LIMIT_LO = 9,
    TEXEDITOR_ROLE_OP = 10,
    TEXEDITOR_ROLE_DELIM = 11,
    TEXEDITOR_ROLE_CELL = 12
} texeditor_math_role_t;

typedef struct {
    int32_t x_sp, y_sp;
    int32_t width_sp, height_sp, depth_sp;
    uint16_t font_id;
    uint16_t char_code;
    uint32_t color_rgba;
    uint64_t src_tag;
    uint8_t role;
    uint8_t _pad[3];
    uint32_t group_id;
} texeditor_display_glyph_t;

typedef struct {
    int32_t x_sp, y_sp;
    int32_t width_sp, height_sp;
    uint32_t color_rgba;
    uint64_t src_tag;
    uint8_t role;
    uint8_t _pad[3];
    uint32_t group_id;
} texeditor_display_rule_t;

typedef struct {
    int32_t x_sp, y_sp;
    int32_t width_sp, height_sp;
    uint32_t special_type;
    uint64_t src_tag;
} texeditor_display_special_t;

typedef struct {
    uint32_t group_id;
    uint32_t align_id;
    uint16_t file_id;
    uint32_t cmd_offset;
    int32_t  x_sp, y_sp;
    int32_t  width_sp, height_sp, depth_sp;
} texeditor_align_cell_t;

typedef struct {
    int page_num;
    int32_t page_width_sp;
    int32_t page_height_sp;
    double extract_us;
    uint32_t applied_edit_seq;
    texeditor_display_glyph_t *glyphs;
    size_t glyph_count;
    size_t glyph_cap;
    texeditor_display_rule_t *rules;
    size_t rule_count;
    size_t rule_cap;
    texeditor_display_special_t *specials;
    size_t special_count;
    size_t special_cap;
    texeditor_align_cell_t *cells;
    size_t cell_count;
    size_t cell_cap;
} texeditor_display_list_t;

/* C API */
void texeditor_src_tag_init(void);
void texeditorsrctaggetavail(halfword p);
void texeditorsrctaggetnode(halfword r, integer s);
void texeditorsrctagnewligature(halfword p, halfword q);
void texeditorsrctaggetnextstart(void);
void texeditorsrctaggetnextend(void);
void texeditorsrctagmacrocall(void);
void texeditorsrctagmacroframe(void);
void texeditorsrctagnewchar(halfword p);
void texeditorsrctagmlistenter(halfword q);
void texeditorsrctagcopynode(halfword r, halfword p);
void texeditorsrctagcopytoken(halfword dst, halfword src);
void texeditorsrctaghyphsave(halfword ha, halfword r);
void texeditorsrctaghyphapply(halfword dst, integer idx);
void texeditorsrctaghyphpushhyphen(integer idx);
void texeditorsrctaghyphpophyphen(integer idx);
void texeditorsrctagendtokenlist(void);
void texeditorsrctagonswitch(void);
void texeditorsrctagfield(halfword p);
void texeditorsrctagcopyfield(halfword dst, halfword src);
void texeditorsrctagcleanboxbegin(void);
void texeditorsrctagcleanboxend(void);
void texeditorsrctagfutureletbegin(void);
void texeditorsrctagfutureletend(void);
void texeditorsrctagexpbegin(void);
void texeditorsrctagexpend(void);
void texeditorsrctagmlistbegin(void);
void texeditorsrctagmlistend(void);
void texeditormathnextrole(integer role);
void texeditorsrctagalignpush(void);
void texeditorsrctagalignpop(void);
void texeditorsrctagaligncell(halfword u);
void texeditorbigswitchenter(void);
void texeditorbigswitchleave(void);
void texeditorgxtnestedbegin(void);
void texeditorgxtnestedend(void);
void texeditor_reset_big_switch_state(void);

#define TEXEDITOR_MAX_CACHED_PAGES 10240
#define TEXEDITOR_DL_LRU_DEFAULT_PAGES TEXEDITOR_MAX_CACHED_PAGES
#define TEXEDITOR_PAGE_SUMMARY_MAX_FILES 4
#define TEXEDITOR_RG_MAKE(role, gid) \
    ((((uint64_t)(role) & 0xFFULL) << 32) | ((uint64_t)(gid) & 0xFFFFFFFFULL))
#define TEXEDITOR_RG_MAKE_EX(role, gid, aux) \
    ((((uint64_t)(aux) & 0xFFFFFFULL) << 40) | \
     (((uint64_t)(role) & 0xFFULL) << 32) | \
     ((uint64_t)(gid) & 0xFFFFFFFFULL))
#define TEXEDITOR_RG_ROLE(rg) ((uint8_t)(((rg) >> 32) & 0xFFU))
#define TEXEDITOR_RG_GID(rg)  ((uint32_t)((rg) & 0xFFFFFFFFULL))
#define TEXEDITOR_RG_AUX(rg)  ((uint32_t)(((rg) >> 40) & 0xFFFFFFULL))

extern uint64_t *texeditor_mem_src_tag;
extern uint64_t *texeditor_mem_role_group;

void texeditor_src_tag_init(void);
void texeditor_src_tag_reset_all(void);
void texeditor_src_tag_free(void);

void texeditor_dl_init(void);
void texeditor_dl_begin_retypeset(void);
void texeditor_dl_abort_retypeset(void);
texeditor_display_list_t *texeditor_extract_display_list(halfword p, int shipping_page);
const texeditor_display_list_t *texeditor_get_last_display_list(void);
const texeditor_display_list_t *texeditor_get_page_display_list(int page_num);
void texeditor_serialize_display_list_json(FILE *f, const texeditor_display_list_t *dl);
void texeditor_serialize_display_list_json_compact(FILE *f, const texeditor_display_list_t *dl);
int texeditor_dump_display_list_json(const char *filename);
int texeditor_dump_display_list_binary(const char *filename);
typedef struct {
    uint16_t file_id;
    uint32_t char_offset;
    uint32_t macro_offset;
    uint32_t cursor_offset;
    uint32_t token_end;
    uint8_t role;
    uint8_t is_after;
    uint8_t is_rule;
    uint8_t _pad;
    uint32_t group_id;
    int32_t x_sp, y_sp;
    int32_t width_sp, height_sp, depth_sp;
} texeditor_hit_result_t;

int texeditor_hit_test(int page_num, int32_t x_sp, int32_t y_sp,
                       uint16_t *out_file_id, uint32_t *out_char_off, uint32_t *out_macro_off);
int texeditor_hit_test_ex(int page_num, int32_t x_sp, int32_t y_sp,
                          uint16_t *out_file_id, uint32_t *out_char_off, uint32_t *out_macro_off,
                          uint8_t *out_role, uint32_t *out_group_id);
int texeditor_hit_test_resolved(int page_num, int32_t x_sp, int32_t y_sp,
                                texeditor_hit_result_t *out_res);
int texeditor_find_glyph_by_offset(int page_num, uint32_t char_offset,
                                   int *out_page, texeditor_display_glyph_t *out_glyph);
int texeditor_find_glyph_by_offset_ex(int page_num, uint16_t file_id, uint32_t char_offset,
                                      int *out_page, texeditor_display_glyph_t *out_glyph);
int texeditor_find_glyph_by_offset_pref(int page_num, uint16_t file_id, uint32_t char_offset,
                                        int prefer_page, int32_t prefer_x_sp, int32_t prefer_y_sp,
                                        int *out_page, texeditor_display_glyph_t *out_glyph);
int texeditor_get_total_pages(void);
void texeditor_invalidate_cached_pages_after(int last_valid_page);
int texeditor_dl_has_page_summary(int page_num);
int texeditor_dl_find_candidate_pages(uint16_t file_id, uint32_t char_offset, int *out_pages, int max_out);
int texeditor_dl_get_loaded_cache_count(void);
void texeditor_dl_set_lru_cap(int max_pages);
uint64_t texeditor_dl_shift_tag(uint64_t tag, uint16_t file_id, size_t edit_offset, size_t delete_len, size_t insert_len);
void texeditor_dl_adjust_offsets(uint16_t file_id, size_t edit_offset, size_t delete_len, size_t insert_len);
uint32_t texeditor_dl_get_edit_seq(void);
void texeditor_dl_reset_edit_log(void);
uint64_t texeditor_dl_replay_tag_edits(uint64_t tag, uint32_t from_seq);
void texeditor_dl_on_finish(void);

#endif /* TEXEDITOR_DISPLAY_LIST_H */
