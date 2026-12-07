/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 Yufeng Shen */
/*
 * vfs_aux.c — Milestone 2: In-Memory Virtual File System (VFS),
 * Partitioned .aux/.toc/.out Manager, and Image Bounding-Box Cache.
 *
 * Included via engine/src/texeditor_engine.c at the bottom of pdftexdir/utils.c.
 *
 * Environment Variables (all optional; stderr is 100% silent when unset):
 *   TEXEDITOR_VFS_REPORT=1           Print VFS, partitioned .aux, and image cache report to stderr
 *   TEXEDITOR_VFS_SELFTEST=1         Run O(1) cursor seek/rewind & in-memory buffer patch self-test
 *   TEXEDITOR_VFS_REPLACE="old=>new" Apply an in-memory edit to buffered .tex files without touching disk
 *   TEXEDITOR_VFS_STATE="<path>"     Load/save aux_read_snapshot, old_aux_writes[P], and image cache across runs
 *   TEXEDITOR_AUX_MEMORY_ONLY=1      Serve .aux/.toc/.out strictly from aux_read_snapshot (no disk read/write)
 *   TEXEDITOR_SKIP_IMAGE_WRITE=1     Skip writeimage() PDF stream emission (bounding-box-only mode)
 */

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include "texeditor_platform.h"
#if TEXEDITOR_OS_POSIX
#  include <unistd.h>
#  include <fcntl.h>
#  ifdef __APPLE__
#    include <mach-o/dyld.h>
#  endif
#elif TEXEDITOR_OS_WASM
#  include <unistd.h>
#  include <fcntl.h>
#endif
#include <md5.h>
#include "vfs_aux.h"
#include "worker_ipc.h"
#include "display_list.h"

extern void getfilesize(integer s);
extern void getfilemoddate(integer s);
extern void getmd5sum(integer s, int file);
extern void getfiledump(integer s, int offset, int length);
extern string output_directory;
extern int argc;
extern char **argv;

static int    texeditor_saved_argc = 0;
static char **texeditor_saved_argv = NULL;

static int texeditor_is_absolute_path(const char *p)
{
    return texeditor_is_abs_path(p);
}

#if TEXEDITOR_OS_WASM
/* ============================================================================
 * WASM On-Demand kpathsea Package/Font Resolver + Negative Miss Cache
 * ============================================================================ */

#define TEXEDITOR_WASM_MISS_CACHE_SIZE 1024
typedef struct {
    uint32_t hash;
    int fmt;
    int used;
    char name[128];
} texeditor_wasm_miss_entry_t;

static texeditor_wasm_miss_entry_t texeditor_wasm_miss_cache[TEXEDITOR_WASM_MISS_CACHE_SIZE];

static uint32_t texeditor_wasm_hash_key(const char *s, int fmt)
{
    uint32_t h = 2166136261u ^ (uint32_t)fmt;
    while (s && *s) {
        h ^= (uint8_t)*s++;
        h *= 16777619u;
    }
    return h ? h : 1u;
}

static void texeditor_wasm_clear_miss_cache(void)
{
    memset(texeditor_wasm_miss_cache, 0, sizeof(texeditor_wasm_miss_cache));
}

static int texeditor_wasm_is_miss_cached(const char *name, int fmt)
{
    if (!name || !name[0] || strlen(name) >= sizeof(texeditor_wasm_miss_cache[0].name)) {
        return 0;
    }
    uint32_t h = texeditor_wasm_hash_key(name, fmt);
    size_t idx = (size_t)(h % TEXEDITOR_WASM_MISS_CACHE_SIZE);
    for (int probe = 0; probe < 8; probe++) {
        size_t slot = (idx + (size_t)probe) % TEXEDITOR_WASM_MISS_CACHE_SIZE;
        if (!texeditor_wasm_miss_cache[slot].used) return 0;
        if (texeditor_wasm_miss_cache[slot].hash == h &&
            texeditor_wasm_miss_cache[slot].fmt == fmt &&
            strcmp(texeditor_wasm_miss_cache[slot].name, name) == 0) {
            return 1;
        }
    }
    return 0;
}

static void texeditor_wasm_record_miss(const char *name, int fmt)
{
    if (!name || !name[0] || strlen(name) >= sizeof(texeditor_wasm_miss_cache[0].name)) {
        return;
    }
    uint32_t h = texeditor_wasm_hash_key(name, fmt);
    size_t idx = (size_t)(h % TEXEDITOR_WASM_MISS_CACHE_SIZE);
    for (int probe = 0; probe < 8; probe++) {
        size_t slot = (idx + (size_t)probe) % TEXEDITOR_WASM_MISS_CACHE_SIZE;
        if (!texeditor_wasm_miss_cache[slot].used ||
            (texeditor_wasm_miss_cache[slot].hash == h &&
             texeditor_wasm_miss_cache[slot].fmt == fmt &&
             strcmp(texeditor_wasm_miss_cache[slot].name, name) == 0)) {
            texeditor_wasm_miss_cache[slot].used = 1;
            texeditor_wasm_miss_cache[slot].hash = h;
            texeditor_wasm_miss_cache[slot].fmt = fmt;
            snprintf(texeditor_wasm_miss_cache[slot].name, sizeof(texeditor_wasm_miss_cache[slot].name), "%s", name);
            return;
        }
    }
}

EM_JS(int, texeditor_js_resolve_texmf, (const char *name_ptr, int fmt, char *out_buf, int out_cap), {
    if (typeof globalThis.__texeditorResolveTexmf !== 'function') {
        return 0;
    }
    var name = UTF8ToString(name_ptr);
    var resolved = globalThis.__texeditorResolveTexmf(name, fmt);
    if (!resolved || typeof resolved !== 'string' || resolved.length === 0) {
        return 0;
    }
    stringToUTF8(resolved, out_buf, out_cap);
    return 1;
});

extern string *__real_kpathsea_find_file_generic(kpathsea kpse, const_string name,
                                                kpse_file_format_type format,
                                                boolean must_exist, boolean all);

string *__wrap_kpathsea_find_file_generic(kpathsea kpse, const_string name,
                                          kpse_file_format_type format,
                                          boolean must_exist, boolean all)
{
    (void)must_exist;
    /* Pass must_exist=0 so kpathsea does not fork() mktex* in WASM before our JS hook runs. */
    string *res = __real_kpathsea_find_file_generic(kpse, name, format, 0, all);
    if (res != NULL && res[0] != NULL) {
        return res;
    }
    static int in_wrap = 0;
    if (in_wrap || name == NULL || name[0] == '\0' || texeditor_wasm_is_miss_cached(name, (int)format)) {
        return res;
    }
    in_wrap = 1;
    char resolved_buf[1024];
    resolved_buf[0] = '\0';
    int ok = texeditor_js_resolve_texmf(name, (int)format, resolved_buf, (int)sizeof(resolved_buf));
    in_wrap = 0;
    if (ok > 0 && resolved_buf[0] != '\0') {
        free(res);
        string *out = (string *)xmalloc(2 * sizeof(string));
        out[0] = xstrdup(resolved_buf);
        out[1] = NULL;
        return out;
    }
    texeditor_wasm_record_miss(name, (int)format);
    return res;
}
#else
static inline void texeditor_wasm_clear_miss_cache(void) {}
#endif

#define TEXEDITOR_VFS_MAX_FILES      512
#define TEXEDITOR_MAX_AUX_STREAMS    16
#define TEXEDITOR_MAX_AUX_PAGES      10240
#define TEXEDITOR_MAX_IMG_CACHE      256
#define TEXEDITOR_MAX_VIRT_IMGS      8192
#define TEXEDITOR_VFS_CURSOR_MAGIC   0x54455856U /* "TEXV" */
#define TEXEDITOR_AUX_STREAM_MAGIC   0x54455841U /* "TEXA" */
#define TEXEDITOR_STATE_FILE_MAGIC   0x54585653U /* "TXVS" */
#define TEXEDITOR_ONE_HUNDRED_INCH   473628672L

/* Growable byte buffer */
typedef struct {
    uint8_t *data;
    size_t len;
    size_t cap;
} texeditor_buf_t;

/* In-memory VFS file entry */
typedef struct {
    int in_use;
    int is_aux_snapshot;
    char name[256];
    char full_path[1024];
    uint8_t *data;
    size_t len;
    size_t cap;
    int open_count;
    int line_reads;
} texeditor_vfs_file_t;

/* Per-page checkpoint cursor record captured at texeditorafteroutput() */
typedef struct {
    int page_num;
    int src_line;
    int input_slot;
    int vfs_file_idx;
    size_t byte_offset;
    size_t line_start_offset;
} texeditor_page_cursor_t;

/* Partitioned auxiliary stream (.aux, .toc, .out, etc.) */
typedef struct {
    uint32_t magic;
    int in_use;
    int write_slot;         /* 0..15 while open, -1 when closed */
    int was_opened_out;
    char name[256];
    char full_path[1024];
    texeditor_buf_t read_snapshot;
    texeditor_buf_t prev_read_snapshot;
    texeditor_buf_t *imm_writes;
    texeditor_buf_t *aux_writes;
    texeditor_buf_t *old_imm_writes;
    texeditor_buf_t *old_aux_writes;
    uint8_t *has_old_imm_writes;
    uint8_t *has_old_aux_writes;
    uint8_t *page_converged;
    int aux_writes_cap;
    texeditor_buf_t assembled_output;
} texeditor_aux_stream_t;

/* Virtual image instance created by texeditor_vfs_readimage */
typedef struct {
    int in_use;
    int cache_idx;
    integer real_img;       /* >= 0 if writeimg.c entry exists, -1 if pure cache hit */
    char req_name[512];
    char page_name[128];
    integer page_num;
    integer colorspace;
    integer pagebox;
    integer pdfmajorversion;
    integer pdfminorversion;
    integer pdfinclusionerrorlevel;
    integer group_ref;
} texeditor_virt_img_t;

/* Static state */
static texeditor_vfs_file_t texeditor_vfs_files[TEXEDITOR_VFS_MAX_FILES];
static int texeditor_vfs_file_count = 0;

static texeditor_vfs_cursor_t texeditor_vfs_input_slots[TEXEDITOR_MAX_IN_OPEN];
static texeditor_vfs_cursor_t texeditor_vfs_read_slots[TEXEDITOR_MAX_READ_SLOTS];

static texeditor_page_cursor_t texeditor_page_cursors[TEXEDITOR_MAX_AUX_PAGES];
static int texeditor_page_cursor_count = 0;

static texeditor_aux_stream_t texeditor_aux_streams[TEXEDITOR_MAX_AUX_STREAMS];
static uint8_t texeditor_page_all_converged[TEXEDITOR_MAX_AUX_PAGES];
static int texeditor_has_loaded_prev_state = 0;
static int texeditor_max_shipped_page = 0;
static int texeditor_committed_max_page = 0;
static int texeditor_shipped_since_last_output = 0;

static texeditor_img_cache_entry_t texeditor_img_cache[TEXEDITOR_MAX_IMG_CACHE];
static int texeditor_img_cache_count = 0;
static int texeditor_img_cache_hits = 0;
static int texeditor_img_cache_misses = 0;

static texeditor_virt_img_t texeditor_virt_imgs[TEXEDITOR_MAX_VIRT_IMGS];
static int texeditor_virt_img_count = 0;

static int texeditor_vfs_report_enabled = -1;
static int texeditor_vfs_selftest_passed = 0;
static int texeditor_vfs_selftest_ran = 0;
static int texeditor_vfs_replace_applied = 0;
static int texeditor_vfs_total_line_reads = 0;

/*
 * ============================================================================
 * Internal Helpers
 * ============================================================================
 */

static int texeditor_aux_ensure_page_cap(texeditor_aux_stream_t *st, int page_needed);
static texeditor_aux_stream_t *texeditor_find_aux_stream(const char *name);
static texeditor_aux_stream_t *texeditor_find_or_create_aux_stream(const char *name);

static int texeditor_is_vfs_report_enabled(void)
{
    if (texeditor_vfs_report_enabled < 0) {
        const char *env = getenv("TEXEDITOR_VFS_REPORT");
        texeditor_vfs_report_enabled = (env != NULL && env[0] != '\0' && env[0] != '0') ? 1 : 0;
    }
    return texeditor_vfs_report_enabled;
}

static int texeditor_env_flag(const char *name)
{
    const char *env = getenv(name);
    return (env != NULL && env[0] != '\0' && env[0] != '0') ? 1 : 0;
}

static void texeditor_buf_ensure(texeditor_buf_t *b, size_t add_len)
{
    size_t needed = b->len + add_len + 1;
    if (needed <= b->cap) {
        return;
    }
    size_t new_cap = (b->cap == 0) ? 256 : b->cap * 2;
    while (new_cap < needed) {
        new_cap *= 2;
    }
    uint8_t *new_data = (uint8_t *)realloc(b->data, new_cap);
    if (new_data == NULL) {
        return;
    }
    b->data = new_data;
    b->cap = new_cap;
}

static void texeditor_buf_append(texeditor_buf_t *b, const uint8_t *src, size_t len)
{
    if (len == 0 || src == NULL) {
        return;
    }
    texeditor_buf_ensure(b, len);
    if (b->data != NULL && b->len + len < b->cap) {
        memcpy(b->data + b->len, src, len);
        b->len += len;
        b->data[b->len] = '\0';
    }
}

static void texeditor_buf_append_byte(texeditor_buf_t *b, uint8_t ch)
{
    texeditor_buf_ensure(b, 1);
    if (b->data != NULL && b->len + 1 < b->cap) {
        b->data[b->len++] = ch;
        b->data[b->len] = '\0';
    }
}

static void texeditor_buf_set(texeditor_buf_t *b, const uint8_t *src, size_t len)
{
    b->len = 0;
    texeditor_buf_ensure(b, len);
    if (b->data != NULL) {
        if (len > 0 && src != NULL) {
            memcpy(b->data, src, len);
        }
        b->len = len;
        b->data[len] = '\0';
    }
}

/* Strip leading "./" or ".\" for canonical name comparison */
static const char *texeditor_canonical_name(const char *name)
{
    if (name == NULL) {
        return "";
    }
    while (name[0] == '.' && (name[1] == '/' || name[1] == '\\')) {
        name += 2;
    }
    return name;
}

const char *texeditor_basename(const char *path)
{
    if (path == NULL) {
        return "";
    }
    const char *fwd = strrchr(path, '/');
    const char *back = strrchr(path, '\\');
    const char *sep = fwd;
    if (back != NULL && (sep == NULL || back > sep)) {
        sep = back;
    }
    return (sep != NULL) ? (sep + 1) : path;
}

static int texeditor_names_match(const char *a, const char *b)
{
    const char *ca = texeditor_canonical_name(a);
    const char *cb = texeditor_canonical_name(b);
    if (strcmp(ca, cb) == 0) {
        return 1;
    }
    if (strcmp(texeditor_basename(ca), texeditor_basename(cb)) == 0) {
        return 1;
    }
    return 0;
}

static int texeditor_img_cache_find_name(const char *name)
{
    if (name == NULL || name[0] == '\0') {
        return -1;
    }
    const char *base = texeditor_canonical_name(name);
    for (int i = 0; i < texeditor_img_cache_count; i++) {
        const texeditor_img_cache_entry_t *e = &texeditor_img_cache[i];
        if (texeditor_names_match(e->req_name, name) ||
            texeditor_names_match(e->req_name, base)) {
            return i;
        }
    }
    return -1;
}

static int texeditor_strcasecmp_ascii(const char *a, const char *b)
{
    while (*a && *b) {
        int ca = tolower((unsigned char)*a);
        int cb = tolower((unsigned char)*b);
        if (ca != cb) return ca - cb;
        a++;
        b++;
    }
    return tolower((unsigned char)*a) - tolower((unsigned char)*b);
}

static int texeditor_has_ext(const char *name, const char *ext)
{
    if (name == NULL || ext == NULL) {
        return 0;
    }
    size_t nlen = strlen(name);
    size_t elen = strlen(ext);
    return (nlen >= elen && texeditor_strcasecmp_ascii(name + nlen - elen, ext) == 0) ? 1 : 0;
}

static int texeditor_is_aux_filename(const char *name)
{
    return texeditor_has_ext(name, ".aux") ||
           texeditor_has_ext(name, ".toc") ||
           texeditor_has_ext(name, ".out") ||
           texeditor_has_ext(name, ".lof") ||
           texeditor_has_ext(name, ".lot") ||
           texeditor_has_ext(name, ".nav") ||
           texeditor_has_ext(name, ".snm") ||
           texeditor_has_ext(name, ".bcf") ||
           texeditor_has_ext(name, ".glo") ||
           texeditor_has_ext(name, ".idx") ||
           texeditor_has_ext(name, ".brf") ||
           texeditor_has_ext(name, ".vrb") ||
           texeditor_has_ext(name, ".los") ||
           texeditor_has_ext(name, ".lol") ||
           texeditor_has_ext(name, ".loa") ||
           texeditor_has_ext(name, ".nlo");
}

static int texeditor_should_buffer_in_vfs(const char *name)
{
    return texeditor_has_ext(name, ".tex") ||
           texeditor_has_ext(name, ".ltx") ||
           texeditor_is_aux_filename(name);
}

static void texeditor_extract_nameof_file(char *out_buf, size_t out_cap)
{
    if (out_cap == 0) {
        return;
    }
    if (nameoffile == NULL || namelength <= 0) {
        out_buf[0] = '\0';
        return;
    }
    size_t copy_len = (size_t)namelength;
    if (copy_len >= out_cap) {
        copy_len = out_cap - 1;
    }
    memcpy(out_buf, (const char *)(nameoffile + 1), copy_len);
    out_buf[copy_len] = '\0';
}

static void texeditor_set_nameof_file(const char *str)
{
    if (str == NULL) {
        return;
    }
    size_t len = strlen(str);
    if (nameoffile != NULL) {
        free(nameoffile);
    }
    nameoffile = (ASCIIcode *)xmalloc(len + 2);
    memcpy(nameoffile + 1, str, len + 1);
    namelength = (integer)len;
}

/* Pointer range check: is f a VFS input/read cursor? */
static texeditor_vfs_cursor_t *texeditor_as_vfs_cursor(FILE *f)
{
    if (f == NULL) {
        return NULL;
    }
    uintptr_t addr = (uintptr_t)f;
    uintptr_t in_begin = (uintptr_t)&texeditor_vfs_input_slots[0];
    uintptr_t in_end   = (uintptr_t)&texeditor_vfs_input_slots[TEXEDITOR_MAX_IN_OPEN];
    if (addr >= in_begin && addr < in_end) {
        texeditor_vfs_cursor_t *c = (texeditor_vfs_cursor_t *)f;
        if (c->magic == TEXEDITOR_VFS_CURSOR_MAGIC) {
            return c;
        }
    }
    uintptr_t rd_begin = (uintptr_t)&texeditor_vfs_read_slots[0];
    uintptr_t rd_end   = (uintptr_t)&texeditor_vfs_read_slots[TEXEDITOR_MAX_READ_SLOTS];
    if (addr >= rd_begin && addr < rd_end) {
        texeditor_vfs_cursor_t *c = (texeditor_vfs_cursor_t *)f;
        if (c->magic == TEXEDITOR_VFS_CURSOR_MAGIC) {
            return c;
        }
    }
    return NULL;
}

/* Pointer range check: is f a partitioned aux stream? */
static texeditor_aux_stream_t *texeditor_as_aux_stream(FILE *f)
{
    if (f == NULL) {
        return NULL;
    }
    uintptr_t addr = (uintptr_t)f;
    uintptr_t st_begin = (uintptr_t)&texeditor_aux_streams[0];
    uintptr_t st_end   = (uintptr_t)&texeditor_aux_streams[TEXEDITOR_MAX_AUX_STREAMS];
    if (addr >= st_begin && addr < st_end) {
        texeditor_aux_stream_t *st = (texeditor_aux_stream_t *)f;
        if (st->magic == TEXEDITOR_AUX_STREAM_MAGIC) {
            return st;
        }
    }
    return NULL;
}

/*
 * ============================================================================
 * 1. In-Memory .tex VFS & O(1) Cursor Implementation
 * ============================================================================
 */

int texeditor_vfs_find_file(const char *name)
{
    if (name == NULL || name[0] == '\0') {
        return -1;
    }
    for (int i = 0; i < texeditor_vfs_file_count; i++) {
        if (texeditor_vfs_files[i].in_use &&
            (texeditor_names_match(texeditor_vfs_files[i].name, name) ||
             texeditor_names_match(texeditor_vfs_files[i].full_path, name))) {
            return i;
        }
    }
    /* Also try appending ".tex" if no extension was given */
    if (strchr(texeditor_basename(name), '.') == NULL) {
        char with_tex[512];
        snprintf(with_tex, sizeof(with_tex), "%s.tex", name);
        for (int i = 0; i < texeditor_vfs_file_count; i++) {
            if (texeditor_vfs_files[i].in_use &&
                (texeditor_names_match(texeditor_vfs_files[i].name, with_tex) ||
                 texeditor_names_match(texeditor_vfs_files[i].full_path, with_tex))) {
                return i;
            }
        }
    }
    return -1;
}

int texeditor_vfs_set_file(const char *name, const uint8_t *data, size_t len)
{
    if (name == NULL || name[0] == '\0') {
        return -1;
    }
    int idx = texeditor_vfs_find_file(name);
    if (idx < 0) {
        if (texeditor_vfs_file_count >= TEXEDITOR_VFS_MAX_FILES) {
            return -1;
        }
        idx = texeditor_vfs_file_count++;
        memset(&texeditor_vfs_files[idx], 0, sizeof(texeditor_vfs_file_t));
        texeditor_vfs_files[idx].in_use = 1;
        snprintf(texeditor_vfs_files[idx].name, sizeof(texeditor_vfs_files[idx].name),
                 "%s", texeditor_canonical_name(name));
        snprintf(texeditor_vfs_files[idx].full_path, sizeof(texeditor_vfs_files[idx].full_path),
                 "%s", name);
    }

    texeditor_vfs_file_t *vf = &texeditor_vfs_files[idx];
    size_t needed = len + 1;
    if (vf->cap < needed) {
        size_t new_cap = (vf->cap == 0) ? 4096 : vf->cap * 2;
        while (new_cap < needed) {
            new_cap *= 2;
        }
        uint8_t *new_buf = (uint8_t *)realloc(vf->data, new_cap);
        if (new_buf == NULL) {
            return -1;
        }
        vf->data = new_buf;
        vf->cap = new_cap;
    }
    if (len > 0 && data != NULL) {
        memcpy(vf->data, data, len);
    }
    vf->len = len;
    if (vf->data != NULL) {
        vf->data[len] = '\0';
    }
    vf->is_aux_snapshot = texeditor_is_aux_filename(vf->name);
    texeditor_wasm_clear_miss_cache();
    return idx;
}

int texeditor_vfs_patch_file(int vfs_file_idx, size_t offset, size_t delete_len,
                             const uint8_t *insert_data, size_t insert_len)
{
    if (vfs_file_idx < 0 || vfs_file_idx >= texeditor_vfs_file_count ||
        !texeditor_vfs_files[vfs_file_idx].in_use) {
        return -1;
    }
    texeditor_vfs_file_t *vf = &texeditor_vfs_files[vfs_file_idx];
    if (offset > vf->len) {
        offset = vf->len;
    }
    if (offset + delete_len > vf->len) {
        delete_len = vf->len - offset;
    }
    size_t new_len = vf->len - delete_len + insert_len;
    if (new_len + 1 > vf->cap) {
        size_t new_cap = (vf->cap == 0) ? 4096 : vf->cap * 2;
        while (new_cap < new_len + 1) {
            new_cap *= 2;
        }
        uint8_t *new_buf = (uint8_t *)realloc(vf->data, new_cap);
        if (new_buf == NULL) {
            return -1;
        }
        vf->data = new_buf;
        vf->cap = new_cap;
    }
    size_t tail_len = vf->len - (offset + delete_len);
    if (tail_len > 0 && insert_len != delete_len) {
        memmove(vf->data + offset + insert_len,
                vf->data + offset + delete_len,
                tail_len);
    }
    if (insert_len > 0 && insert_data != NULL) {
        memcpy(vf->data + offset, insert_data, insert_len);
    }
    vf->len = new_len;
    vf->data[new_len] = '\0';
    if (insert_len != delete_len) {
        ssize_t delta = (ssize_t)insert_len - (ssize_t)delete_len;
        for (int s = 0; s < TEXEDITOR_MAX_IN_OPEN; s++) {
            if (texeditor_vfs_input_slots[s].active && texeditor_vfs_input_slots[s].vfs_file_idx == vfs_file_idx) {
                if (texeditor_vfs_input_slots[s].byte_offset > offset + delete_len) {
                    texeditor_vfs_input_slots[s].byte_offset = (size_t)((ssize_t)texeditor_vfs_input_slots[s].byte_offset + delta);
                }
                if (texeditor_vfs_input_slots[s].line_start_offset > offset + delete_len) {
                    texeditor_vfs_input_slots[s].line_start_offset = (size_t)((ssize_t)texeditor_vfs_input_slots[s].line_start_offset + delta);
                }
            }
        }
    }
    texeditor_arena_adjust_checkpoint_offsets(vfs_file_idx, offset, delete_len, insert_len);
    texeditor_dl_adjust_offsets((uint16_t)(vfs_file_idx + 1), offset, delete_len, insert_len);
    return 0;
}

int texeditor_vfs_replace_text(int vfs_file_idx, const char *old_str, const char *new_str)
{
    if (vfs_file_idx < 0 || vfs_file_idx >= texeditor_vfs_file_count ||
        !texeditor_vfs_files[vfs_file_idx].in_use ||
        old_str == NULL || old_str[0] == '\0' || new_str == NULL) {
        return 0;
    }
    size_t old_len = strlen(old_str);
    size_t new_len = strlen(new_str);
    int count = 0;
    size_t search_pos = 0;

    while (search_pos + old_len <= texeditor_vfs_files[vfs_file_idx].len) {
        texeditor_vfs_file_t *vf = &texeditor_vfs_files[vfs_file_idx];
        uint8_t *haystack = vf->data + search_pos;
        size_t rem = vf->len - search_pos;
        uint8_t *found = NULL;
        for (size_t i = 0; i + old_len <= rem; i++) {
            if (memcmp(haystack + i, old_str, old_len) == 0) {
                found = haystack + i;
                break;
            }
        }
        if (found == NULL) {
            break;
        }
        size_t match_off = (size_t)(found - vf->data);
        if (texeditor_vfs_patch_file(vfs_file_idx, match_off, old_len,
                                     (const uint8_t *)new_str, new_len) != 0) {
            break;
        }
        count++;
        search_pos = match_off + new_len;
    }
    return count;
}

size_t texeditor_vfs_get_byte_offset(int input_slot)
{
    if (input_slot < 0 || input_slot >= TEXEDITOR_MAX_IN_OPEN) {
        return 0;
    }
    return texeditor_vfs_input_slots[input_slot].byte_offset;
}

size_t texeditor_vfs_get_line_start_offset(int input_slot)
{
    if (input_slot < 0 || input_slot >= TEXEDITOR_MAX_IN_OPEN) {
        return 0;
    }
    return texeditor_vfs_input_slots[input_slot].line_start_offset;
}

void texeditor_vfs_save_slots(texeditor_vfs_cursor_t in_slots[TEXEDITOR_MAX_IN_OPEN],
                              texeditor_vfs_cursor_t rd_slots[TEXEDITOR_MAX_READ_SLOTS])
{
    if (in_slots) {
        memcpy(in_slots, texeditor_vfs_input_slots, sizeof(texeditor_vfs_input_slots));
    }
    if (rd_slots) {
        memcpy(rd_slots, texeditor_vfs_read_slots, sizeof(texeditor_vfs_read_slots));
    }
}

void texeditor_vfs_restore_slots(const texeditor_vfs_cursor_t in_slots[TEXEDITOR_MAX_IN_OPEN],
                                 const texeditor_vfs_cursor_t rd_slots[TEXEDITOR_MAX_READ_SLOTS])
{
    if (in_slots) {
        memcpy(texeditor_vfs_input_slots, in_slots, sizeof(texeditor_vfs_input_slots));
    }
    if (rd_slots) {
        memcpy(texeditor_vfs_read_slots, rd_slots, sizeof(texeditor_vfs_read_slots));
    }
}

int texeditor_vfs_seek_slot(int input_slot, size_t byte_offset)
{
    if (input_slot < 0 || input_slot >= TEXEDITOR_MAX_IN_OPEN) {
        return -1;
    }
    texeditor_vfs_cursor_t *c = &texeditor_vfs_input_slots[input_slot];
    if (!c->active || c->vfs_file_idx < 0 || c->vfs_file_idx >= texeditor_vfs_file_count) {
        return -1;
    }
    texeditor_vfs_file_t *vf = &texeditor_vfs_files[c->vfs_file_idx];
    if (byte_offset > vf->len) {
        byte_offset = vf->len;
    }
    c->byte_offset = byte_offset;
    c->line_start_offset = byte_offset;
    return 0;
}

int texeditor_vfs_has_more_input(void)
{
    int max_s = (int)inopen;
    if (max_s >= TEXEDITOR_MAX_IN_OPEN) {
        max_s = TEXEDITOR_MAX_IN_OPEN - 1;
    }
    for (int s = 1; s <= max_s; s++) {
        if (texeditor_vfs_input_slots[s].active) {
            int fidx = texeditor_vfs_input_slots[s].vfs_file_idx;
            if (fidx >= 0 && fidx < texeditor_vfs_file_count) {
                if (texeditor_vfs_input_slots[s].byte_offset < texeditor_vfs_files[fidx].len) {
                    return 1;
                }
            }
        }
    }
    return 0;
}

/* Apply optional TEXEDITOR_VFS_REPLACE="old1=>new1;;old2=>new2" to a loaded .tex file */
static void texeditor_apply_env_vfs_replace(int vfs_idx)
{
    const char *spec = getenv("TEXEDITOR_VFS_REPLACE");
    if (spec == NULL || spec[0] == '\0') {
        return;
    }
    char buf[4096];
    snprintf(buf, sizeof(buf), "%s", spec);
    char *cursor = buf;
    while (cursor != NULL && cursor[0] != '\0') {
        char *next_rule = strstr(cursor, ";;");
        if (next_rule != NULL) {
            *next_rule = '\0';
            next_rule += 2;
        }
        char *sep = strstr(cursor, "=>");
        if (sep != NULL) {
            *sep = '\0';
            const char *old_str = cursor;
            const char *new_str = sep + 2;
            texeditor_vfs_replace_applied += texeditor_vfs_replace_text(vfs_idx, old_str, new_str);
        }
        cursor = next_rule;
    }
}

void texeditor_vfs_apply_replacements(void)
{
    for (int i = 0; i < texeditor_vfs_file_count; i++) {
        if (texeditor_vfs_files[i].in_use &&
            (texeditor_has_ext(texeditor_vfs_files[i].name, ".tex") ||
             texeditor_has_ext(texeditor_vfs_files[i].name, ".ltx"))) {
            texeditor_apply_env_vfs_replace(i);
        }
    }
}

/* Run O(1) cursor seek/rewind & in-memory patch self-test on the first opened .tex slot */
static void texeditor_run_vfs_cursor_selftest(int input_slot)
{
    if (texeditor_vfs_selftest_ran || !texeditor_env_flag("TEXEDITOR_VFS_SELFTEST")) {
        return;
    }
    texeditor_vfs_selftest_ran = 1;

    texeditor_vfs_cursor_t *c = &texeditor_vfs_input_slots[input_slot];
    if (!c->active || c->vfs_file_idx < 0) {
        return;
    }
    texeditor_vfs_file_t *vf = &texeditor_vfs_files[c->vfs_file_idx];
    if (vf->len < 4) {
        return;
    }

    /* Save TeX buffer state */
    int saved_first = (int)first;
    int saved_last = (int)last;
    int saved_reads = vf->line_reads;
    int saved_total_reads = texeditor_vfs_total_line_reads;

    /* 1. Read line 1 (advances byte_offset from 0 -> off1) */
    texeditor_vfs_seek_slot(input_slot, 0);
    boolean ok1 = texeditor_vfs_input_ln((alphafile)c, true);
    size_t off1 = texeditor_vfs_get_byte_offset(input_slot);
    int len1 = (int)(last - first);
    uint8_t line1_copy[512];
    if (len1 > (int)sizeof(line1_copy)) {
        len1 = (int)sizeof(line1_copy);
    }
    if (len1 > 0) {
        memcpy(line1_copy, &buffer[first], (size_t)len1);
    }

    /* 2. Read line 2 (advances byte_offset from off1 -> off2) */
    boolean ok2 = texeditor_vfs_input_ln((alphafile)c, true);
    size_t off2 = texeditor_vfs_get_byte_offset(input_slot);

    /* 3. Rewind cursor back to 0 in O(1) and verify line 1 matches byte-for-byte */
    texeditor_vfs_seek_slot(input_slot, 0);
    boolean ok1_rewind = texeditor_vfs_input_ln((alphafile)c, true);
    size_t off1_rewind = texeditor_vfs_get_byte_offset(input_slot);
    int len1_rewind = (int)(last - first);
    int rewind_match = (ok1 && ok1_rewind && off1 == off1_rewind &&
                        len1 == len1_rewind &&
                        (len1 == 0 || memcmp(line1_copy, &buffer[first], (size_t)len1) == 0));

    /* 4. Patch in-memory buffer at offset 0 (insert "%VFS_PATCH\n"), rewind to 0, verify read */
    const char *patch_str = "%VFS_PATCH\n";
    size_t patch_len = strlen(patch_str);
    texeditor_vfs_patch_file(c->vfs_file_idx, 0, 0, (const uint8_t *)patch_str, patch_len);
    texeditor_vfs_seek_slot(input_slot, 0);
    boolean ok_patch = texeditor_vfs_input_ln((alphafile)c, true);
    size_t off_patch = texeditor_vfs_get_byte_offset(input_slot);
    int patch_len_read = (int)(last - first);
    int patch_match = (ok_patch && off_patch == patch_len && patch_len_read == 10 &&
                       buffer[first] == xord['%'] && buffer[first + 1] == xord['V']);

    /* 5. Remove temporary patch and rewind cursor back to 0 for clean compilation */
    texeditor_vfs_patch_file(c->vfs_file_idx, 0, patch_len, NULL, 0);
    texeditor_vfs_seek_slot(input_slot, 0);

    first = saved_first;
    last = saved_last;
    vf->line_reads = saved_reads;
    texeditor_vfs_total_line_reads = saved_total_reads;

    if (rewind_match && patch_match && (ok2 || off2 >= off1)) {
        texeditor_vfs_selftest_passed = 1;
    }
}

boolean texeditor_vfs_open_in(alphafile *f_ptr, integer fmt)
{
    if (iniversion || f_ptr == NULL) {
        return open_in_or_pipe(f_ptr, fmt, FOPEN_RBIN_MODE);
    }

    int is_read = -1;
    int slot = -1;
    if (inputfile != NULL && f_ptr >= &inputfile[1] && f_ptr <= &inputfile[maxinopen]) {
        is_read = 0;
        slot = (int)(f_ptr - inputfile);
    } else if (f_ptr >= &readfile[0] && f_ptr < &readfile[TEXEDITOR_MAX_READ_SLOTS]) {
        is_read = 1;
        slot = (int)(f_ptr - readfile);
    }

    if (slot < 0) {
        return open_in_or_pipe(f_ptr, fmt, FOPEN_RBIN_MODE);
    }

    char req_name[512];
    texeditor_extract_nameof_file(req_name, sizeof(req_name));

#if TEXEDITOR_OS_WASM
    if (req_name[0] == '|') {
        printf("\n{\"event\":\"wasm_unsupported\",\"reason\":\"shell_escape\",\"detail\":\"pipe input command requires native/cloud engine\"}\n");
        fflush(stdout);
        return false;
    }
#endif

    /*
     * 1. Check if the file is already buffered in our VFS (including pre-loaded
     *    .tex buffers and aux_read_snapshot for .aux / .toc / .out).
     */
    int vfs_idx = texeditor_vfs_find_file(req_name);
    if (vfs_idx >= 0) {
        texeditor_vfs_file_t *vf = &texeditor_vfs_files[vfs_idx];
        texeditor_set_nameof_file(vf->name);
        if (fullnameoffile != NULL) {
            free(fullnameoffile);
        }
        fullnameoffile = xstrdup(vf->full_path[0] ? vf->full_path : vf->name);
        recorder_record_input(fullnameoffile);

        texeditor_vfs_cursor_t *c = is_read
            ? &texeditor_vfs_read_slots[slot]
            : &texeditor_vfs_input_slots[slot];
        c->magic = TEXEDITOR_VFS_CURSOR_MAGIC;
        c->active = 1;
        c->is_readfile = is_read;
        c->slot_index = slot;
        c->vfs_file_idx = vfs_idx;
        c->byte_offset = 0;
        c->line_start_offset = 0;
        vf->open_count++;
        *f_ptr = (alphafile)c;
        return true;
    }

    /*
     * 1b. If this file is in our image metadata cache and the disk image is missing/preview mode,
     *     serve an empty VFS buffer so \openin checks succeed without touching disk.
     */
    if (texeditor_img_cache_find_name(req_name) >= 0) {
        int img_vfs = texeditor_vfs_find_file(req_name);
        if (img_vfs < 0) {
            img_vfs = texeditor_vfs_set_file(req_name, (const uint8_t *)"", 0);
        }
        if (img_vfs >= 0) {
            texeditor_vfs_file_t *vf = &texeditor_vfs_files[img_vfs];
            texeditor_set_nameof_file(vf->name);
            if (fullnameoffile != NULL) {
                free(fullnameoffile);
            }
            fullnameoffile = xstrdup(vf->name);
            texeditor_vfs_cursor_t *c = is_read
                ? &texeditor_vfs_read_slots[slot]
                : &texeditor_vfs_input_slots[slot];
            c->magic = TEXEDITOR_VFS_CURSOR_MAGIC;
            c->active = 1;
            c->is_readfile = is_read;
            c->slot_index = slot;
            c->vfs_file_idx = img_vfs;
            c->byte_offset = 0;
            c->line_start_offset = 0;
            vf->open_count++;
            *f_ptr = (alphafile)c;
            return true;
        }
    }

    /*
     * 2. If TEXEDITOR_AUX_MEMORY_ONLY=1 is active and this is an .aux/.toc/.out file
     *    that is not in aux_read_snapshot, do not fall back to disk.
     */
    if ((texeditor_is_aux_filename(req_name) || texeditor_find_aux_stream(req_name) != NULL) &&
        texeditor_env_flag("TEXEDITOR_AUX_MEMORY_ONLY")) {
        return false;
    }

    /*
     * 3. Resolve and open via Web2C's open_in_or_pipe.
     */
    if (!open_in_or_pipe(f_ptr, fmt, FOPEN_RBIN_MODE)) {
        return false;
    }

    char resolved_name[512];
    texeditor_extract_nameof_file(resolved_name, sizeof(resolved_name));
    const char *full_path = (fullnameoffile != NULL) ? fullnameoffile : resolved_name;

    if (!texeditor_should_buffer_in_vfs(resolved_name) &&
        !texeditor_should_buffer_in_vfs(full_path)) {
        return true;
    }

    /*
     * 4. Slurp the entire .tex / .aux / .toc / .out file into VFS memory and
     *    close the underlying OS FILE* immediately.
     *    If TEXEDITOR_VFS_OVERLAY_DIR is set (shadow reconciliation worker), prefer
     *    unsaved .tex/.ltx buffers from that overlay directory without touching disk.
     */
    FILE *real_fp = *f_ptr;
    FILE *src_fp = real_fp;
    FILE *overlay_fp = NULL;
    const char *overlay_dir = getenv("TEXEDITOR_VFS_OVERLAY_DIR");
    if (overlay_dir != NULL && overlay_dir[0] != '\0' &&
        (texeditor_has_ext(resolved_name, ".tex") || texeditor_has_ext(resolved_name, ".ltx"))) {
        const char *rel = texeditor_canonical_name(resolved_name);
        char ov_path[1024];
        if (rel[0] != '\0' && rel[0] != '/' && rel[0] != '\\' &&
            !(isalpha((unsigned char)rel[0]) && rel[1] == ':') &&
            strstr(rel, "..") == NULL) {
            snprintf(ov_path, sizeof(ov_path), "%s/%s", overlay_dir, rel);
            overlay_fp = fopen(ov_path, "rb");
        }
        if (overlay_fp == NULL) {
            const char *base = texeditor_basename(resolved_name);
            if (base[0] != '\0' && strcmp(base, ".") != 0 && strcmp(base, "..") != 0) {
                snprintf(ov_path, sizeof(ov_path), "%s/%s", overlay_dir, base);
                overlay_fp = fopen(ov_path, "rb");
            }
        }
        if (overlay_fp != NULL) {
            src_fp = overlay_fp;
        }
    }

    texeditor_buf_t tmp = {NULL, 0, 0};
    uint8_t chunk[8192];
    size_t nread = 0;
    while ((nread = fread(chunk, 1, sizeof(chunk), src_fp)) > 0) {
        texeditor_buf_append(&tmp, chunk, nread);
    }
    if (overlay_fp != NULL) {
        fclose(overlay_fp);
    }
    close_file_or_pipe(real_fp);

    vfs_idx = texeditor_vfs_set_file(resolved_name, tmp.data, tmp.len);
    if (vfs_idx >= 0 && texeditor_is_aux_filename(resolved_name)) {
        texeditor_aux_stream_t *aux_st = texeditor_find_or_create_aux_stream(resolved_name);
        if (aux_st != NULL && aux_st->prev_read_snapshot.len == 0 && tmp.len > 0) {
            texeditor_buf_set(&aux_st->read_snapshot, tmp.data, tmp.len);
            texeditor_buf_set(&aux_st->prev_read_snapshot, tmp.data, tmp.len);
        }
    }
    free(tmp.data);
    if (vfs_idx < 0) {
        return false;
    }
    texeditor_vfs_file_t *vf = &texeditor_vfs_files[vfs_idx];
    snprintf(vf->full_path, sizeof(vf->full_path), "%s", full_path);

    if (texeditor_has_ext(vf->name, ".tex") || texeditor_has_ext(vf->name, ".ltx")) {
        texeditor_apply_env_vfs_replace(vfs_idx);
    }

    texeditor_vfs_cursor_t *c = is_read
        ? &texeditor_vfs_read_slots[slot]
        : &texeditor_vfs_input_slots[slot];
    c->magic = TEXEDITOR_VFS_CURSOR_MAGIC;
    c->active = 1;
    c->is_readfile = is_read;
    c->slot_index = slot;
    c->vfs_file_idx = vfs_idx;
    c->byte_offset = 0;
    c->line_start_offset = 0;
    vf->open_count++;
    *f_ptr = (alphafile)c;

    if (!is_read && (texeditor_has_ext(vf->name, ".tex") || texeditor_has_ext(vf->name, ".ltx"))) {
        texeditor_run_vfs_cursor_selftest(slot);
        if (!texeditor_arena_is_initialized()) {
            texeditor_arena_init();
        }
    }

    return true;
}

boolean texeditor_vfs_input_ln(alphafile f, boolean bypass_eoln)
{
    (void)bypass_eoln;
    texeditor_vfs_cursor_t *c = texeditor_as_vfs_cursor(f);
    if (c == NULL) {
        return input_line(f);
    }
    if (!c->active || c->vfs_file_idx < 0 || c->vfs_file_idx >= texeditor_vfs_file_count) {
        return false;
    }
    texeditor_vfs_file_t *vf = &texeditor_vfs_files[c->vfs_file_idx];
    last = first;

    if (c->byte_offset >= vf->len) {
        return false;
    }

    c->line_start_offset = c->byte_offset;
    size_t pos = c->byte_offset;
    while (pos < vf->len) {
        uint8_t ch = vf->data[pos++];
        if (ch == '\n') {
            break;
        }
        if (ch == '\r') {
            if (pos < vf->len && vf->data[pos] == '\n') {
                pos++;
            }
            break;
        }
        if (last >= bufsize) {
            ASCIIcode *new_buffer = xretalloc(buffer, bufsize + 1000, ASCIIcode);
            buffer = new_buffer;
            bufsize += 1000;
        }
        buffer[last++] = ch;
    }
    c->byte_offset = pos;

    /* Strip trailing ASCII spaces and map through xord[], identical to input_line() */
    while (last > first && buffer[last - 1] == ' ') {
        --last;
    }
    for (int k = (int)first; k < (int)last; k++) {
        buffer[k] = xord[(uint8_t)buffer[k]];
    }
    if (last >= maxbufstack) {
        maxbufstack = last + 1;
    }

    vf->line_reads++;
    texeditor_vfs_total_line_reads++;
    return true;
}

/*
 * ============================================================================
 * 2. Partitioned .aux / .toc / .out Manager Implementation
 * ============================================================================
 */

static int texeditor_aux_ensure_page_cap(texeditor_aux_stream_t *st, int page_needed)
{
    if (st == NULL || page_needed < 0) return 0;
    if (page_needed >= TEXEDITOR_MAX_AUX_PAGES) page_needed = TEXEDITOR_MAX_AUX_PAGES - 1;
    if (page_needed < st->aux_writes_cap) return 1;

    int new_cap = (st->aux_writes_cap <= 0) ? 64 : st->aux_writes_cap * 2;
    while (new_cap <= page_needed) {
        new_cap *= 2;
    }
    if (new_cap > TEXEDITOR_MAX_AUX_PAGES) {
        new_cap = TEXEDITOR_MAX_AUX_PAGES;
    }

    int old_cap = st->aux_writes_cap;
    texeditor_buf_t *ni = (texeditor_buf_t *)realloc(st->imm_writes, (size_t)new_cap * sizeof(texeditor_buf_t));
    texeditor_buf_t *na = (texeditor_buf_t *)realloc(st->aux_writes, (size_t)new_cap * sizeof(texeditor_buf_t));
    texeditor_buf_t *noi = (texeditor_buf_t *)realloc(st->old_imm_writes, (size_t)new_cap * sizeof(texeditor_buf_t));
    texeditor_buf_t *noa = (texeditor_buf_t *)realloc(st->old_aux_writes, (size_t)new_cap * sizeof(texeditor_buf_t));
    uint8_t *nhi = (uint8_t *)realloc(st->has_old_imm_writes, (size_t)new_cap);
    uint8_t *nha = (uint8_t *)realloc(st->has_old_aux_writes, (size_t)new_cap);
    uint8_t *npc = (uint8_t *)realloc(st->page_converged, (size_t)new_cap);

    if (ni) st->imm_writes = ni;
    if (na) st->aux_writes = na;
    if (noi) st->old_imm_writes = noi;
    if (noa) st->old_aux_writes = noa;
    if (nhi) st->has_old_imm_writes = nhi;
    if (nha) st->has_old_aux_writes = nha;
    if (npc) st->page_converged = npc;
    if (!ni || !na || !noi || !noa || !nhi || !nha || !npc) {
        return 0;
    }

    size_t delta = (size_t)(new_cap - old_cap);
    memset(st->imm_writes + old_cap, 0, delta * sizeof(texeditor_buf_t));
    memset(st->aux_writes + old_cap, 0, delta * sizeof(texeditor_buf_t));
    memset(st->old_imm_writes + old_cap, 0, delta * sizeof(texeditor_buf_t));
    memset(st->old_aux_writes + old_cap, 0, delta * sizeof(texeditor_buf_t));
    memset(st->has_old_imm_writes + old_cap, 0, delta);
    memset(st->has_old_aux_writes + old_cap, 0, delta);
    memset(st->page_converged + old_cap, 0, delta);
    st->aux_writes_cap = new_cap;
    return 1;
}

static texeditor_aux_stream_t *texeditor_find_aux_stream(const char *name)
{
    if (name == NULL || name[0] == '\0') {
        return NULL;
    }
    for (int i = 0; i < TEXEDITOR_MAX_AUX_STREAMS; i++) {
        if (texeditor_aux_streams[i].in_use &&
            (texeditor_names_match(texeditor_aux_streams[i].name, name) ||
             texeditor_names_match(texeditor_aux_streams[i].full_path, name))) {
            return &texeditor_aux_streams[i];
        }
    }
    return NULL;
}

static texeditor_aux_stream_t *texeditor_find_or_create_aux_stream(const char *name)
{
    if (name == NULL || name[0] == '\0') {
        return NULL;
    }
    for (int i = 0; i < TEXEDITOR_MAX_AUX_STREAMS; i++) {
        if (texeditor_aux_streams[i].in_use &&
            texeditor_names_match(texeditor_aux_streams[i].name, name)) {
            return &texeditor_aux_streams[i];
        }
    }
    for (int i = 0; i < TEXEDITOR_MAX_AUX_STREAMS; i++) {
        if (!texeditor_aux_streams[i].in_use) {
            texeditor_aux_stream_t *st = &texeditor_aux_streams[i];
            memset(st, 0, sizeof(*st));
            st->magic = TEXEDITOR_AUX_STREAM_MAGIC;
            st->in_use = 1;
            st->write_slot = -1;
            snprintf(st->name, sizeof(st->name), "%s", texeditor_canonical_name(name));
            snprintf(st->full_path, sizeof(st->full_path), "%s", name);
            texeditor_aux_ensure_page_cap(st, 64);
            return st;
        }
    }
    return NULL;
}

static void texeditor_aux_finalize_stream(texeditor_aux_stream_t *st)
{
    if (st == NULL || !st->in_use || !st->was_opened_out) {
        return;
    }
    st->assembled_output.len = 0;
    if (st->aux_writes_cap > 0) {
        texeditor_buf_append(&st->assembled_output, st->imm_writes[0].data, st->imm_writes[0].len);
    }
    int max_p = texeditor_max_shipped_page;
    if ((int)totalpages > max_p) {
        max_p = (int)totalpages;
    }
    if (max_p >= TEXEDITOR_MAX_AUX_PAGES) {
        max_p = TEXEDITOR_MAX_AUX_PAGES - 1;
    }
    for (int p = 1; p <= max_p && p < st->aux_writes_cap; p++) {
        texeditor_buf_append(&st->assembled_output, st->aux_writes[p].data, st->aux_writes[p].len);
        texeditor_buf_append(&st->assembled_output, st->imm_writes[p].data, st->imm_writes[p].len);
    }

    /* Update in-memory read_snapshot and VFS immediately (used by \end{document} \@@input\jobname.aux) */
    texeditor_buf_set(&st->read_snapshot, st->assembled_output.data, st->assembled_output.len);
    texeditor_vfs_set_file(st->name, st->assembled_output.data, st->assembled_output.len);

    /* Flush assembled output to disk unless running in strict memory-only or worker mode */
    if (!texeditor_env_flag("TEXEDITOR_AUX_MEMORY_ONLY") && !texeditor_is_worker_enabled()) {
        char disk_path[1024];
        const char *base_path = st->full_path[0] ? st->full_path : st->name;
        if (output_directory != NULL && output_directory[0] != '\0' &&
            !texeditor_is_abs_path(base_path)) {
            snprintf(disk_path, sizeof(disk_path), "%s/%s", output_directory, base_path);
        } else {
            snprintf(disk_path, sizeof(disk_path), "%s", base_path);
        }
        FILE *fp = fopen(disk_path, "wb");
        if (fp != NULL) {
            if (st->assembled_output.len > 0 && st->assembled_output.data != NULL) {
                fwrite(st->assembled_output.data, 1, st->assembled_output.len, fp);
            }
            fclose(fp);
        }
    }
    st->write_slot = -1;
}

static int texeditor_vfs_in_shipout = 0;

typedef struct {
    uint8_t in_use;
    uint8_t was_opened_out;
    int16_t write_slot;
    int max_page;
    size_t *imm_lens;
    size_t *aux_lens;
    size_t len_cap;
    uint8_t *packed_data;
    size_t packed_len;
    size_t packed_cap;
} texeditor_aux_stream_snap_t;

struct texeditor_aux_snapshot {
    int max_shipped_page;
    int page_cursor_count;
    texeditor_aux_stream_snap_t streams[TEXEDITOR_MAX_AUX_STREAMS];
};

texeditor_aux_snapshot_t *texeditor_vfs_save_aux_state(texeditor_aux_snapshot_t *reuse, int totalpages_val)
{
    texeditor_aux_snapshot_t *snap = reuse;
    if (snap == NULL) {
        snap = (texeditor_aux_snapshot_t *)calloc(1, sizeof(*snap));
        if (snap == NULL) {
            return NULL;
        }
    }

    int save_max = totalpages_val;
    if (texeditor_max_shipped_page > save_max) {
        save_max = texeditor_max_shipped_page;
    }
    if (save_max < 0) {
        save_max = 0;
    }
    if (save_max >= TEXEDITOR_MAX_AUX_PAGES) {
        save_max = TEXEDITOR_MAX_AUX_PAGES - 1;
    }

    snap->max_shipped_page = texeditor_max_shipped_page;
    snap->page_cursor_count = texeditor_page_cursor_count;

    size_t count = (size_t)(save_max + 1);
    for (int i = 0; i < TEXEDITOR_MAX_AUX_STREAMS; i++) {
        const texeditor_aux_stream_t *st = &texeditor_aux_streams[i];
        texeditor_aux_stream_snap_t *ss = &snap->streams[i];
        ss->in_use = (uint8_t)(st->in_use ? 1 : 0);
        ss->was_opened_out = (uint8_t)(st->was_opened_out ? 1 : 0);
        ss->write_slot = (int16_t)st->write_slot;
        ss->max_page = save_max;
        ss->packed_len = 0;

        if (!st->in_use || !st->was_opened_out) {
            continue;
        }

        if (count > ss->len_cap) {
            size_t *new_imm = (size_t *)realloc(ss->imm_lens, count * sizeof(size_t));
            size_t *new_aux = (size_t *)realloc(ss->aux_lens, count * sizeof(size_t));
            if (new_imm == NULL || new_aux == NULL) {
                if (new_imm != NULL) ss->imm_lens = new_imm;
                if (new_aux != NULL) ss->aux_lens = new_aux;
                return snap;
            }
            ss->imm_lens = new_imm;
            ss->aux_lens = new_aux;
            ss->len_cap = count;
        }

        size_t total_bytes = 0;
        for (int p = 0; p <= save_max; p++) {
            size_t ilen = (p < st->aux_writes_cap) ? st->imm_writes[p].len : 0;
            size_t alen = (p < st->aux_writes_cap) ? st->aux_writes[p].len : 0;
            ss->imm_lens[p] = ilen;
            ss->aux_lens[p] = alen;
            total_bytes += ilen + alen;
        }

        if (total_bytes > ss->packed_cap) {
            uint8_t *new_buf = (uint8_t *)realloc(ss->packed_data, total_bytes);
            if (new_buf == NULL) {
                return snap;
            }
            ss->packed_data = new_buf;
            ss->packed_cap = total_bytes;
        }

        size_t off = 0;
        for (int p = 0; p <= save_max; p++) {
            size_t ilen = ss->imm_lens[p];
            if (ilen > 0 && p < st->aux_writes_cap && st->imm_writes[p].data != NULL) {
                memcpy(ss->packed_data + off, st->imm_writes[p].data, ilen);
                off += ilen;
            }
            size_t alen = ss->aux_lens[p];
            if (alen > 0 && p < st->aux_writes_cap && st->aux_writes[p].data != NULL) {
                memcpy(ss->packed_data + off, st->aux_writes[p].data, alen);
                off += alen;
            }
        }
        ss->packed_len = off;
    }

    return snap;
}

void texeditor_vfs_restore_aux_state(const texeditor_aux_snapshot_t *snap, int totalpages_val)
{
    (void)totalpages_val;
    texeditor_vfs_in_shipout = 0;
    texeditor_shipped_since_last_output = 0;
    if (snap == NULL) {
        return;
    }

    texeditor_max_shipped_page = snap->max_shipped_page;
    texeditor_page_cursor_count = snap->page_cursor_count;
    for (int p = snap->max_shipped_page + 1; p < TEXEDITOR_MAX_AUX_PAGES; p++) {
        if (p >= 0) {
            texeditor_page_all_converged[p] = 0;
        }
    }

    for (int i = 0; i < TEXEDITOR_MAX_AUX_STREAMS; i++) {
        texeditor_aux_stream_t *st = &texeditor_aux_streams[i];
        const texeditor_aux_stream_snap_t *ss = &snap->streams[i];
        if (!st->in_use) {
            continue;
        }
        if (!ss->in_use || !ss->was_opened_out) {
            st->was_opened_out = 0;
            st->write_slot = -1;
            for (int p = 0; p < st->aux_writes_cap; p++) {
                st->imm_writes[p].len = 0;
                st->aux_writes[p].len = 0;
                st->page_converged[p] = 0;
            }
            continue;
        }

        st->was_opened_out = 1;
        st->write_slot = (int)ss->write_slot;
        if (!texeditor_aux_ensure_page_cap(st, ss->max_page + 1)) {
            continue;
        }
        size_t off = 0;
        for (int p = 0; p <= ss->max_page && p < st->aux_writes_cap; p++) {
            size_t ilen = ss->imm_lens[p];
            if (ilen > 0 && off + ilen <= ss->packed_len) {
                if (st->imm_writes[p].len != ilen || st->imm_writes[p].data == NULL ||
                    memcmp(st->imm_writes[p].data, ss->packed_data + off, ilen) != 0) {
                    texeditor_buf_set(&st->imm_writes[p], ss->packed_data + off, ilen);
                }
                off += ilen;
            } else {
                st->imm_writes[p].len = 0;
            }
            size_t alen = ss->aux_lens[p];
            if (alen > 0 && off + alen <= ss->packed_len) {
                if (st->aux_writes[p].len != alen || st->aux_writes[p].data == NULL ||
                    memcmp(st->aux_writes[p].data, ss->packed_data + off, alen) != 0) {
                    texeditor_buf_set(&st->aux_writes[p], ss->packed_data + off, alen);
                }
                off += alen;
            } else {
                st->aux_writes[p].len = 0;
            }
            if (p > snap->max_shipped_page) {
                st->page_converged[p] = 0;
            }
        }
        /* Clear the next page about to be re-typeset without truncating downstream pages
         * (> ss->max_page + 1) unless starting from C_0 (totalpages_val == 0). */
        int clear_start = ss->max_page + 1;
        int clear_end = (totalpages_val == 0) ? (st->aux_writes_cap - 1) : clear_start;
        for (int p = clear_start; p <= clear_end && p < st->aux_writes_cap; p++) {
            st->imm_writes[p].len = 0;
            st->aux_writes[p].len = 0;
            st->page_converged[p] = 0;
        }
    }
}

void texeditor_vfs_free_aux_snapshot(texeditor_aux_snapshot_t *snap)
{
    if (snap == NULL) {
        return;
    }
    for (int i = 0; i < TEXEDITOR_MAX_AUX_STREAMS; i++) {
        free(snap->streams[i].imm_lens);
        free(snap->streams[i].aux_lens);
        free(snap->streams[i].packed_data);
    }
    free(snap);
}

int texeditor_vfs_is_aux_opened_out(void)
{
    for (int i = 0; i < TEXEDITOR_MAX_AUX_STREAMS; i++) {
        if (texeditor_aux_streams[i].in_use && texeditor_aux_streams[i].was_opened_out) {
            return 1;
        }
    }
    return 0;
}

boolean texeditor_vfs_open_out(alphafile *f_ptr)
{
    if (iniversion || f_ptr == NULL) {
        return open_out_or_pipe(f_ptr, FOPEN_W_MODE);
    }

    if (f_ptr >= &writefile[0] && f_ptr < &writefile[TEXEDITOR_MAX_AUX_STREAMS]) {
        int j = (int)(f_ptr - writefile);
        char out_name[512];
        texeditor_extract_nameof_file(out_name, sizeof(out_name));
#if TEXEDITOR_OS_WASM
        if (out_name[0] == '|') {
            printf("\n{\"event\":\"wasm_unsupported\",\"reason\":\"shell_escape\",\"detail\":\"pipe output command requires native/cloud engine\"}\n");
            fflush(stdout);
            return false;
        }
#endif
        texeditor_aux_stream_t *st = texeditor_find_or_create_aux_stream(out_name);
        if (st != NULL) {
            if (output_directory != NULL && output_directory[0] != '\0' &&
                !texeditor_is_abs_path(out_name)) {
                snprintf(st->full_path, sizeof(st->full_path), "%s/%s", output_directory, out_name);
            } else {
                snprintf(st->full_path, sizeof(st->full_path), "%s", out_name);
            }
            st->write_slot = j;
            st->was_opened_out = 1;
            texeditor_aux_ensure_page_cap(st, 64);
            /* Clear current-run write partitions while preserving read_snapshot & old_aux_writes */
            for (int p = 0; p < st->aux_writes_cap; p++) {
                st->imm_writes[p].len = 0;
                st->aux_writes[p].len = 0;
            }
            recorder_record_output(st->full_path);
            *f_ptr = (alphafile)st;
            return true;
        }
    }

    return open_out_or_pipe(f_ptr, FOPEN_W_MODE);
}

int texeditor_vfs_putc(int c, FILE *f)
{
    texeditor_aux_stream_t *st = texeditor_as_aux_stream(f);
    if (st == NULL) {
        return fputc(c, f);
    }

    if (texeditor_vfs_in_shipout) {
        /* Inside ship_out of Page P: totalpages is incremented right after pdfvlistout/pdfhlistout */
        int p = (int)totalpages + 1;
        if (p < 1) {
            p = 1;
        } else if (p >= TEXEDITOR_MAX_AUX_PAGES) {
            p = TEXEDITOR_MAX_AUX_PAGES - 1;
        }
        if (texeditor_aux_ensure_page_cap(st, p)) {
            texeditor_buf_append_byte(&st->aux_writes[p], (uint8_t)c);
        }
    } else {
        int p = (int)totalpages;
        if (p < 0) {
            p = 0;
        } else if (p >= TEXEDITOR_MAX_AUX_PAGES) {
            p = TEXEDITOR_MAX_AUX_PAGES - 1;
        }
        if (texeditor_aux_ensure_page_cap(st, p)) {
            texeditor_buf_append_byte(&st->imm_writes[p], (uint8_t)c);
        }
    }
    return (unsigned char)c;
}

void texeditor_vfs_close(alphafile f)
{
    if (f == NULL) {
        return;
    }
    texeditor_vfs_cursor_t *c = texeditor_as_vfs_cursor(f);
    if (c != NULL) {
        c->active = 0;
        return;
    }
    texeditor_aux_stream_t *st = texeditor_as_aux_stream(f);
    if (st != NULL) {
        texeditor_aux_finalize_stream(st);
        return;
    }
    close_file_or_pipe(f);
}

/*
 * ============================================================================
 * 2b. Web2C File Inspection Primitive Redirections (\pdffilesize, etc.)
 * ============================================================================
 */

static int texeditor_vfs_lookup_content(const char *name, const uint8_t **out_data, size_t *out_len)
{
    if (name == NULL || name[0] == '\0') {
        return 0;
    }
    int vfs_idx = texeditor_vfs_find_file(name);
    if (vfs_idx >= 0) {
        if (out_data) *out_data = texeditor_vfs_files[vfs_idx].data;
        if (out_len) *out_len = texeditor_vfs_files[vfs_idx].len;
        return 1;
    }
    texeditor_aux_stream_t *st = texeditor_find_aux_stream(name);
    if (st != NULL) {
        if (st->read_snapshot.len > 0) {
            if (out_data) *out_data = st->read_snapshot.data;
            if (out_len) *out_len = st->read_snapshot.len;
            return 1;
        }
        if (st->assembled_output.len > 0) {
            if (out_data) *out_data = st->assembled_output.data;
            if (out_len) *out_len = st->assembled_output.len;
            return 1;
        }
    }
    int img_idx = texeditor_img_cache_find_name(name);
    if (img_idx >= 0) {
        static const uint8_t dummy_img[4] = {0};
        if (out_data) *out_data = dummy_img;
        if (out_len) *out_len = 1024;
        return 1;
    }
    return 0;
}

void texeditor_vfs_getfilesize(integer s)
{
    char *fn = makecfilename(s);
    const uint8_t *vfs_data = NULL;
    size_t vfs_len = 0;
    if (texeditor_vfs_lookup_content(fn, &vfs_data, &vfs_len)) {
        char buf[32];
        int n = snprintf(buf, sizeof(buf), "%lu", (unsigned long)vfs_len);
        if (n > 0) {
            size_t slen = (size_t)n;
            if ((unsigned)(poolptr + slen) >= (unsigned)poolsize) {
                poolptr = poolsize;
            } else {
                memcpy(&strpool[poolptr], buf, slen);
                poolptr += slen;
            }
        }
        return;
    }
    getfilesize(s);
}

void texeditor_vfs_getfilemoddate(integer s)
{
    char *fn = makecfilename(s);
    const uint8_t *vfs_data = NULL;
    size_t vfs_len = 0;
    if (texeditor_vfs_lookup_content(fn, &vfs_data, &vfs_len)) {
        const char *dummy_time = "D:20261105220000Z";
        size_t slen = strlen(dummy_time);
        if ((unsigned)(poolptr + slen) >= (unsigned)poolsize) {
            poolptr = poolsize;
        } else {
            memcpy(&strpool[poolptr], dummy_time, slen);
            poolptr += slen;
        }
        return;
    }
    getfilemoddate(s);
}

void texeditor_vfs_getmd5sum(strnumber s, boolean file)
{
    if (file) {
        char *fn = makecfilename(s);
        const uint8_t *vfs_data = NULL;
        size_t vfs_len = 0;
        if (texeditor_vfs_lookup_content(fn, &vfs_data, &vfs_len)) {
            md5_state_t state;
            md5_byte_t digest[16];
            char outbuf[33];
            md5_init(&state);
            if (vfs_len > 0 && vfs_data != NULL) {
                md5_append(&state, (const md5_byte_t *)vfs_data, (int)vfs_len);
            }
            md5_finish(&state, digest);
            for (int i = 0; i < 16; i++) {
                snprintf(outbuf + 2 * i, 3, "%02X", digest[i]);
            }
            outbuf[32] = '\0';
            size_t slen = 32;
            if ((unsigned)(poolptr + slen) >= (unsigned)poolsize) {
                poolptr = poolsize;
            } else {
                memcpy(&strpool[poolptr], outbuf, slen);
                poolptr += slen;
            }
            return;
        }
    }
    getmd5sum(s, file);
}

void texeditor_vfs_getfiledump(strnumber s, integer offset, integer length)
{
    if (length == 0) {
        return;
    }
    char *fn = makecfilename(s);
    const uint8_t *vfs_data = NULL;
    size_t vfs_len = 0;
    if (texeditor_vfs_lookup_content(fn, &vfs_data, &vfs_len)) {
        if ((size_t)offset >= vfs_len) {
            return;
        }
        size_t avail = vfs_len - (size_t)offset;
        size_t to_read = (length < (integer)avail) ? (size_t)length : avail;
        char hex[3];
        for (size_t i = 0; i < to_read; i++) {
            if ((unsigned)(poolptr + 2) >= (unsigned)poolsize) {
                poolptr = poolsize;
                break;
            }
            snprintf(hex, sizeof(hex), "%02X", vfs_data[offset + i]);
            strpool[poolptr++] = hex[0];
            strpool[poolptr++] = hex[1];
        }
        return;
    }
    getfiledump(s, (int)offset, (int)length);
}

int texeditor_aux_page_converged(int page_num)
{
    if (page_num < 1 || page_num >= TEXEDITOR_MAX_AUX_PAGES) {
        return 0;
    }
    return texeditor_page_all_converged[page_num] ? 1 : 0;
}

void texeditor_vfs_finalize_all_aux(void)
{
    for (int i = 0; i < TEXEDITOR_MAX_AUX_STREAMS; i++) {
        if (texeditor_aux_streams[i].in_use && texeditor_aux_streams[i].write_slot >= 0) {
            texeditor_aux_finalize_stream(&texeditor_aux_streams[i]);
        }
    }
}

void texeditor_vfs_commit_aux_baseline(void)
{
    texeditor_vfs_finalize_all_aux();

    int max_p = texeditor_max_shipped_page;
    if ((int)totalpages > max_p) {
        max_p = (int)totalpages;
    }
    if (max_p >= TEXEDITOR_MAX_AUX_PAGES) {
        max_p = TEXEDITOR_MAX_AUX_PAGES - 1;
    }
    texeditor_committed_max_page = max_p;
    texeditor_has_loaded_prev_state = 1;

    for (int i = 0; i < TEXEDITOR_MAX_AUX_STREAMS; i++) {
        texeditor_aux_stream_t *st = &texeditor_aux_streams[i];
        if (!st->in_use || !st->was_opened_out) {
            continue;
        }
        texeditor_aux_finalize_stream(st);
        texeditor_buf_set(&st->prev_read_snapshot, st->assembled_output.data, st->assembled_output.len);
        texeditor_aux_ensure_page_cap(st, max_p + 1);
        for (int p = 0; p <= max_p && p < st->aux_writes_cap; p++) {
            texeditor_buf_set(&st->old_imm_writes[p], st->imm_writes[p].data, st->imm_writes[p].len);
            texeditor_buf_set(&st->old_aux_writes[p], st->aux_writes[p].data, st->aux_writes[p].len);
            st->has_old_imm_writes[p] = 1;
            st->has_old_aux_writes[p] = 1;
            st->page_converged[p] = 1;
        }
        for (int p = max_p + 1; p < st->aux_writes_cap; p++) {
            st->old_imm_writes[p].len = 0;
            st->old_aux_writes[p].len = 0;
            st->has_old_imm_writes[p] = 0;
            st->has_old_aux_writes[p] = 0;
        }
        texeditor_page_all_converged[max_p] = 1;
    }
    for (int p = 1; p <= max_p; p++) {
        texeditor_page_all_converged[p] = 1;
    }
}

void texeditor_vfs_prepare_c0_pass(void)
{
    int cur_max = texeditor_max_shipped_page;
    if ((int)totalpages > cur_max) {
        cur_max = (int)totalpages;
    }
    int full_max = (cur_max > texeditor_committed_max_page) ? cur_max : texeditor_committed_max_page;
    if (full_max >= TEXEDITOR_MAX_AUX_PAGES) {
        full_max = TEXEDITOR_MAX_AUX_PAGES - 1;
    }

    for (int i = 0; i < TEXEDITOR_MAX_AUX_STREAMS; i++) {
        texeditor_aux_stream_t *st = &texeditor_aux_streams[i];
        if (!st->in_use) {
            continue;
        }
        if (st->was_opened_out) {
            st->assembled_output.len = 0;
            if (st->aux_writes_cap > 0) {
                texeditor_buf_append(&st->assembled_output, st->imm_writes[0].data, st->imm_writes[0].len);
            }
            for (int p = 1; p <= full_max && p < st->aux_writes_cap; p++) {
                if (p <= cur_max) {
                    texeditor_buf_append(&st->assembled_output, st->aux_writes[p].data, st->aux_writes[p].len);
                    texeditor_buf_append(&st->assembled_output, st->imm_writes[p].data, st->imm_writes[p].len);
                } else {
                    const texeditor_buf_t *ab = (st->aux_writes[p].len > 0 || !st->has_old_aux_writes[p])
                        ? &st->aux_writes[p] : &st->old_aux_writes[p];
                    const texeditor_buf_t *ib = (st->imm_writes[p].len > 0 || !st->has_old_imm_writes[p])
                        ? &st->imm_writes[p] : &st->old_imm_writes[p];
                    texeditor_buf_append(&st->assembled_output, ab->data, ab->len);
                    texeditor_buf_append(&st->assembled_output, ib->data, ib->len);
                }
            }
            texeditor_buf_set(&st->read_snapshot, st->assembled_output.data, st->assembled_output.len);
            texeditor_vfs_set_file(st->name, st->assembled_output.data, st->assembled_output.len);
        }
        for (int p = 0; p < st->aux_writes_cap; p++) {
            st->imm_writes[p].len = 0;
            st->aux_writes[p].len = 0;
            st->page_converged[p] = 0;
        }
        st->write_slot = -1;
        st->was_opened_out = 0;
    }

    texeditor_vfs_in_shipout = 0;
    texeditor_shipped_since_last_output = 0;
    texeditor_max_shipped_page = 0;
    texeditor_page_cursor_count = 0;
    memset(texeditor_page_all_converged, 0, sizeof(texeditor_page_all_converged));
}

int texeditor_vfs_any_aux_changed_full_pass(int max_pages)
{
    if (max_pages < 0) max_pages = 0;
    if (max_pages >= TEXEDITOR_MAX_AUX_PAGES) max_pages = TEXEDITOR_MAX_AUX_PAGES - 1;
    if (max_pages != texeditor_committed_max_page && texeditor_committed_max_page > 0) {
        /* If any stream was written, page count difference likely affects labels/TOC */
        for (int i = 0; i < TEXEDITOR_MAX_AUX_STREAMS; i++) {
            if (texeditor_aux_streams[i].in_use && texeditor_aux_streams[i].was_opened_out) {
                /* Still compare actual assembled bytes below so identical empty aux won't spuriously spin */
                break;
            }
        }
    }
    int cmp_max = (max_pages > texeditor_committed_max_page) ? max_pages : texeditor_committed_max_page;
    for (int i = 0; i < TEXEDITOR_MAX_AUX_STREAMS; i++) {
        texeditor_aux_stream_t *st = &texeditor_aux_streams[i];
        if (!st->in_use) continue;
        if (st->was_opened_out) {
            texeditor_aux_finalize_stream(st);
            if (st->assembled_output.len != st->prev_read_snapshot.len ||
                (st->assembled_output.len > 0 &&
                 memcmp(st->assembled_output.data, st->prev_read_snapshot.data, st->assembled_output.len) != 0)) {
                return 1;
            }
            for (int p = 0; p <= cmp_max && p < st->aux_writes_cap; p++) {
                if (st->has_old_aux_writes[p]) {
                    if (st->aux_writes[p].len != st->old_aux_writes[p].len ||
                        (st->aux_writes[p].len > 0 &&
                         memcmp(st->aux_writes[p].data, st->old_aux_writes[p].data, st->aux_writes[p].len) != 0)) {
                        return 1;
                    }
                } else if (st->aux_writes[p].len > 0) {
                    return 1;
                }
                if (st->has_old_imm_writes[p]) {
                    if (st->imm_writes[p].len != st->old_imm_writes[p].len ||
                        (st->imm_writes[p].len > 0 &&
                         memcmp(st->imm_writes[p].data, st->old_imm_writes[p].data, st->imm_writes[p].len) != 0)) {
                        return 1;
                    }
                } else if (st->imm_writes[p].len > 0 && p > 0) {
                    /* New immediate writes after preamble on first baseline */
                    return 1;
                }
            }
        }
    }
    return 0;
}

void texeditor_vfs_reset_image_groups(void)
{
    for (int i = 0; i < texeditor_virt_img_count; i++) {
        if (texeditor_virt_imgs[i].in_use) {
            texeditor_virt_imgs[i].group_ref = 0;
        }
    }
}

int texeditor_aux_all_converged(void)
{
    if (texeditor_max_shipped_page <= 0) {
        return 1;
    }
    int all_streams_match_prev = 1;
    int any_stream_opened = 0;
    for (int i = 0; i < TEXEDITOR_MAX_AUX_STREAMS; i++) {
        const texeditor_aux_stream_t *st = &texeditor_aux_streams[i];
        if (!st->in_use || !st->was_opened_out) {
            continue;
        }
        any_stream_opened = 1;
        if (st->assembled_output.len != st->prev_read_snapshot.len ||
            (st->assembled_output.len > 0 &&
             memcmp(st->assembled_output.data, st->prev_read_snapshot.data, st->assembled_output.len) != 0)) {
            all_streams_match_prev = 0;
            break;
        }
    }
    if (!any_stream_opened) {
        return 1;
    }
    if (!all_streams_match_prev) {
        return 0;
    }
    if (texeditor_has_loaded_prev_state) {
        for (int p = 1; p <= texeditor_max_shipped_page; p++) {
            if (!texeditor_page_all_converged[p]) {
                return 0;
            }
        }
    }
    return 1;
}

const uint8_t *texeditor_aux_get_page_writes(int page_num, size_t *out_len)
{
    if (out_len != NULL) {
        *out_len = 0;
    }
    if (page_num < 1 || page_num >= TEXEDITOR_MAX_AUX_PAGES) {
        return NULL;
    }
    for (int i = 0; i < TEXEDITOR_MAX_AUX_STREAMS; i++) {
        texeditor_aux_stream_t *st = &texeditor_aux_streams[i];
        if (st->in_use && texeditor_has_ext(st->name, ".aux") && page_num < st->aux_writes_cap) {
            if (out_len != NULL) {
                *out_len = st->aux_writes[page_num].len;
            }
            return st->aux_writes[page_num].data;
        }
    }
    return NULL;
}

const uint8_t *texeditor_aux_get_read_snapshot(const char *name, size_t *out_len)
{
    if (out_len != NULL) {
        *out_len = 0;
    }
    for (int i = 0; i < TEXEDITOR_MAX_AUX_STREAMS; i++) {
        texeditor_aux_stream_t *st = &texeditor_aux_streams[i];
        if (st->in_use && texeditor_names_match(st->name, name)) {
            if (out_len != NULL) {
                *out_len = st->read_snapshot.len;
            }
            return st->read_snapshot.data;
        }
    }
    return NULL;
}

int texeditor_aux_set_read_snapshot(const char *name, const uint8_t *data, size_t len)
{
    texeditor_aux_stream_t *st = texeditor_find_or_create_aux_stream(name);
    if (st == NULL) {
        return -1;
    }
    texeditor_buf_set(&st->read_snapshot, data, len);
    texeditor_buf_set(&st->prev_read_snapshot, data, len);
    return texeditor_vfs_set_file(st->name, data, len);
}

/*
 * ============================================================================
 * 3. Image Bounding-Box Cache Implementation
 * ============================================================================
 */

static int texeditor_img_cache_find_idx(const char *req_name, integer page_num,
                                        const char *page_name, integer pagebox)
{
    const char *pname = (page_name != NULL) ? page_name : "";
    for (int i = 0; i < texeditor_img_cache_count; i++) {
        const texeditor_img_cache_entry_t *e = &texeditor_img_cache[i];
        if (texeditor_names_match(e->req_name, req_name) &&
            e->page_num == page_num &&
            e->pagebox == pagebox &&
            strcmp(e->page_name, pname) == 0) {
            return i;
        }
    }
    return -1;
}

int texeditor_img_cache_register(const texeditor_img_cache_entry_t *entry)
{
    if (entry == NULL || entry->req_name[0] == '\0') {
        return -1;
    }
    int idx = texeditor_img_cache_find_idx(entry->req_name, entry->page_num,
                                           entry->page_name, entry->pagebox);
    if (idx < 0) {
        if (texeditor_img_cache_count >= TEXEDITOR_MAX_IMG_CACHE) {
            return -1;
        }
        idx = texeditor_img_cache_count++;
    }
    int prev_hits = texeditor_img_cache[idx].hit_count;
    texeditor_img_cache[idx] = *entry;
    texeditor_img_cache[idx].hit_count = prev_hits;
    return idx;
}

const texeditor_img_cache_entry_t *texeditor_img_cache_lookup(
    const char *req_name, integer page_num, const char *page_name, integer pagebox)
{
    int idx = texeditor_img_cache_find_idx(req_name, page_num, page_name, pagebox);
    return (idx >= 0) ? &texeditor_img_cache[idx] : NULL;
}

int texeditor_img_cache_get_hits(void)
{
    return texeditor_img_cache_hits;
}

int texeditor_img_cache_get_misses(void)
{
    return texeditor_img_cache_misses;
}

static texeditor_virt_img_t *texeditor_get_virt_img(integer img)
{
    if (img < TEXEDITOR_VIRT_IMG_BASE) {
        return NULL;
    }
    int v_idx = (int)(img - TEXEDITOR_VIRT_IMG_BASE);
    if (v_idx < 0 || v_idx >= texeditor_virt_img_count || !texeditor_virt_imgs[v_idx].in_use) {
        return NULL;
    }
    return &texeditor_virt_imgs[v_idx];
}

integer texeditor_vfs_readimage(strnumber s, integer page_num, strnumber page_name,
                                integer colorspace, integer pagebox,
                                integer pdfmajorversion, integer pdfminorversion,
                                integer pdfinclusionerrorlevel)
{
    if (iniversion) {
        return readimage(s, page_num, page_name, colorspace, pagebox,
                         pdfmajorversion, pdfminorversion, pdfinclusionerrorlevel);
    }

    char req_name[512];
    char pname[128];
    snprintf(req_name, sizeof(req_name), "%s", makecstring(s));
    if (page_name != 0) {
        snprintf(pname, sizeof(pname), "%s", makecstring(page_name));
    } else {
        pname[0] = '\0';
    }

    int cache_idx = texeditor_img_cache_find_idx(req_name, page_num, pname, pagebox);
    integer real_img = -1;

    if (cache_idx >= 0) {
        /*
         * CACHE HIT: Serve (width_sp, height_sp, depth_sp, page_count, ...)
         * directly from texeditor_img_cache[] without invoking pplib/libpng!
         */
        texeditor_img_cache_hits++;
        texeditor_img_cache[cache_idx].hit_count++;
    } else {
        /*
         * CACHE MISS: Parse image once via writeimg.c and populate cache.
         */
        texeditor_img_cache_misses++;
        real_img = readimage(s, page_num, page_name, colorspace, pagebox,
                             pdfmajorversion, pdfminorversion, pdfinclusionerrorlevel);

        texeditor_img_cache_entry_t entry;
        memset(&entry, 0, sizeof(entry));
        snprintf(entry.req_name, sizeof(entry.req_name), "%s", req_name);
        snprintf(entry.page_name, sizeof(entry.page_name), "%s", pname);
        entry.page_num = page_num;
        entry.pagebox = pagebox;
        entry.width = imagewidth(real_img);
        entry.height = imageheight(real_img);
        entry.rotate = imagerotate(real_img);
        entry.x_res = imagexres(real_img);
        entry.y_res = imageyres(real_img);
        entry.num_pages = imagepages(real_img);
        entry.color_depth = imagecolordepth(real_img);
        entry.color_type = imagecolor(real_img);
        entry.is_pdf = ispdfimage(real_img);
        entry.is_png = ispngimage(real_img);
        entry.orig_x = entry.is_pdf ? epdforigx(real_img) : 0;
        entry.orig_y = entry.is_pdf ? epdforigy(real_img) : 0;
        entry.group_ref = getimagegroupref(real_img);
        entry.has_png_group = (entry.is_png && entry.group_ref > 0) ? 1 : 0;

        integer eff_w = (entry.rotate == 90 || entry.rotate == 270) ? entry.height : entry.width;
        integer eff_h = (entry.rotate == 90 || entry.rotate == 270) ? entry.width : entry.height;
        integer eff_xr = (entry.rotate == 90 || entry.rotate == 270) ? entry.y_res : entry.x_res;
        integer eff_yr = (entry.rotate == 90 || entry.rotate == 270) ? entry.x_res : entry.y_res;

        if (entry.is_pdf) {
            entry.width_sp = eff_w;
            entry.height_sp = eff_h;
            entry.depth_sp = 0;
        } else {
            integer rx = (eff_xr > 0 && eff_yr > 0 && eff_xr <= 65535L && eff_yr <= 65535L)
                         ? (100 * eff_xr) : 7200;
            integer ry = (eff_xr > 0 && eff_yr > 0 && eff_xr <= 65535L && eff_yr <= 65535L)
                         ? (100 * eff_yr) : 7200;
            entry.width_sp = extxnoverd(TEXEDITOR_ONE_HUNDRED_INCH, eff_w, rx);
            entry.height_sp = extxnoverd(TEXEDITOR_ONE_HUNDRED_INCH, eff_h, ry);
            entry.depth_sp = 0;
        }
        cache_idx = texeditor_img_cache_register(&entry);
    }

    if (cache_idx < 0 || texeditor_virt_img_count >= TEXEDITOR_MAX_VIRT_IMGS) {
        if (real_img < 0) {
            real_img = readimage(s, page_num, page_name, colorspace, pagebox,
                                 pdfmajorversion, pdfminorversion, pdfinclusionerrorlevel);
        }
        return real_img;
    }

    int v_idx = texeditor_virt_img_count++;
    texeditor_virt_img_t *v = &texeditor_virt_imgs[v_idx];
    memset(v, 0, sizeof(*v));
    v->in_use = 1;
    v->cache_idx = cache_idx;
    v->real_img = real_img;
    snprintf(v->req_name, sizeof(v->req_name), "%s", req_name);
    snprintf(v->page_name, sizeof(v->page_name), "%s", pname);
    v->page_num = page_num;
    v->colorspace = colorspace;
    v->pagebox = pagebox;
    v->pdfmajorversion = pdfmajorversion;
    v->pdfminorversion = pdfminorversion;
    v->pdfinclusionerrorlevel = pdfinclusionerrorlevel;
    if (texeditor_is_pdf_mode() && texeditor_img_cache[cache_idx].has_png_group) {
        v->group_ref = (real_img >= 0 && texeditor_img_cache[cache_idx].group_ref > 0)
            ? texeditor_img_cache[cache_idx].group_ref
            : texeditor_ensure_png_transparent_group();
    } else {
        v->group_ref = texeditor_img_cache[cache_idx].group_ref;
    }

    return (integer)(TEXEDITOR_VIRT_IMG_BASE + v_idx);
}

void texeditor_vfs_writeimage(integer img)
{
    texeditor_virt_img_t *v = texeditor_get_virt_img(img);
    if (v == NULL) {
        writeimage(img);
        return;
    }
    if (!texeditor_is_pdf_mode() && texeditor_env_flag("TEXEDITOR_SKIP_IMAGE_WRITE")) {
        return;
    }
    if (v->real_img < 0) {
        /* Lazily materialize the underlying writeimg.c object only when full PDF bytes are emitted */
        strnumber s_name = maketexstring(v->req_name);
        strnumber s_pname = (v->page_name[0] != '\0') ? maketexstring(v->page_name) : 0;
        v->real_img = readimage(s_name, v->page_num, s_pname, v->colorspace, v->pagebox,
                                v->pdfmajorversion, v->pdfminorversion, v->pdfinclusionerrorlevel);
        if (s_pname != 0) {
            flushstr(s_pname);
        }
        flushstr(s_name);
        if (texeditor_is_pdf_mode() && v->group_ref > 0) {
            setimagegroupref(v->real_img, v->group_ref);
        } else if (v->group_ref > 0) {
            setimagegroupref(v->real_img, v->group_ref);
        } else {
            v->group_ref = getimagegroupref(v->real_img);
        }
    }
    writeimage(v->real_img);
}

void texeditor_vfs_deleteimage(integer img)
{
    texeditor_virt_img_t *v = texeditor_get_virt_img(img);
    if (v == NULL) {
        deleteimage(img);
        return;
    }
    if (v->real_img >= 0) {
        deleteimage(v->real_img);
        v->real_img = -1;
    }
    /* Keep v->in_use = 1 so updateimageprocset(img) after pdfwriteimage() still resolves v! */
}

integer texeditor_vfs_imagewidth(integer img)
{
    texeditor_virt_img_t *v = texeditor_get_virt_img(img);
    return (v != NULL) ? texeditor_img_cache[v->cache_idx].width : imagewidth(img);
}

integer texeditor_vfs_imageheight(integer img)
{
    texeditor_virt_img_t *v = texeditor_get_virt_img(img);
    return (v != NULL) ? texeditor_img_cache[v->cache_idx].height : imageheight(img);
}

integer texeditor_vfs_imagerotate(integer img)
{
    texeditor_virt_img_t *v = texeditor_get_virt_img(img);
    return (v != NULL) ? texeditor_img_cache[v->cache_idx].rotate : imagerotate(img);
}

integer texeditor_vfs_imagexres(integer img)
{
    texeditor_virt_img_t *v = texeditor_get_virt_img(img);
    return (v != NULL) ? texeditor_img_cache[v->cache_idx].x_res : imagexres(img);
}

integer texeditor_vfs_imageyres(integer img)
{
    texeditor_virt_img_t *v = texeditor_get_virt_img(img);
    return (v != NULL) ? texeditor_img_cache[v->cache_idx].y_res : imageyres(img);
}

integer texeditor_vfs_imagepages(integer img)
{
    texeditor_virt_img_t *v = texeditor_get_virt_img(img);
    return (v != NULL) ? texeditor_img_cache[v->cache_idx].num_pages : imagepages(img);
}

integer texeditor_vfs_imagecolordepth(integer img)
{
    texeditor_virt_img_t *v = texeditor_get_virt_img(img);
    return (v != NULL) ? texeditor_img_cache[v->cache_idx].color_depth : imagecolordepth(img);
}

boolean texeditor_vfs_ispdfimage(integer img)
{
    texeditor_virt_img_t *v = texeditor_get_virt_img(img);
    return (v != NULL) ? texeditor_img_cache[v->cache_idx].is_pdf : ispdfimage(img);
}

boolean texeditor_vfs_ispngimage(integer img)
{
    texeditor_virt_img_t *v = texeditor_get_virt_img(img);
    return (v != NULL) ? texeditor_img_cache[v->cache_idx].is_png : ispngimage(img);
}

integer texeditor_vfs_epdforigx(integer img)
{
    texeditor_virt_img_t *v = texeditor_get_virt_img(img);
    return (v != NULL) ? texeditor_img_cache[v->cache_idx].orig_x : epdforigx(img);
}

integer texeditor_vfs_epdforigy(integer img)
{
    texeditor_virt_img_t *v = texeditor_get_virt_img(img);
    return (v != NULL) ? texeditor_img_cache[v->cache_idx].orig_y : epdforigy(img);
}

integer texeditor_vfs_getimagegroupref(integer img)
{
    texeditor_virt_img_t *v = texeditor_get_virt_img(img);
    return (v != NULL) ? v->group_ref : getimagegroupref(img);
}

void texeditor_vfs_setimagegroupref(integer img, integer value)
{
    texeditor_virt_img_t *v = texeditor_get_virt_img(img);
    if (v != NULL) {
        v->group_ref = value;
        if (v->real_img >= 0) {
            setimagegroupref(v->real_img, value);
        }
        return;
    }
    setimagegroupref(img, value);
}

void texeditor_vfs_updateimageprocset(integer img)
{
    texeditor_virt_img_t *v = texeditor_get_virt_img(img);
    if (v != NULL) {
        pdfimageprocset |= texeditor_img_cache[v->cache_idx].color_type;
        return;
    }
    updateimageprocset(img);
}

/*
 * ============================================================================
 * 4. Cross-Pass State Serialization (TEXEDITOR_VFS_STATE)
 * ============================================================================
 */

static void texeditor_load_state_fp(FILE *fp)
{
    if (fp == NULL) {
        return;
    }
    uint32_t magic = 0;
    uint32_t num_streams = 0;
    if (fread(&magic, sizeof(magic), 1, fp) != 1 || magic != TEXEDITOR_STATE_FILE_MAGIC ||
        fread(&num_streams, sizeof(num_streams), 1, fp) != 1) {
        return;
    }

    texeditor_has_loaded_prev_state = 1;

    for (uint32_t i = 0; i < num_streams && i < TEXEDITOR_MAX_AUX_STREAMS; i++) {
        char name[256];
        uint32_t snap_len = 0;
        uint32_t max_p = 0;
        if (fread(name, sizeof(name), 1, fp) != 1 ||
            fread(&snap_len, sizeof(snap_len), 1, fp) != 1) {
            break;
        }
        name[sizeof(name) - 1] = '\0';
        uint8_t *snap_buf = NULL;
        if (snap_len > 0) {
            snap_buf = (uint8_t *)malloc(snap_len);
            if (snap_buf == NULL || fread(snap_buf, 1, snap_len, fp) != snap_len) {
                free(snap_buf);
                break;
            }
        }
        texeditor_aux_set_read_snapshot(name, snap_buf, snap_len);
        free(snap_buf);

        texeditor_aux_stream_t *st = texeditor_find_or_create_aux_stream(name);
        if (fread(&max_p, sizeof(max_p), 1, fp) != 1) {
            break;
        }
        if (st != NULL) {
            texeditor_aux_ensure_page_cap(st, (int)max_p + 1);
        }
        for (uint32_t p = 1; p <= max_p && p < TEXEDITOR_MAX_AUX_PAGES; p++) {
            uint32_t pw_len = 0;
            if (fread(&pw_len, sizeof(pw_len), 1, fp) != 1) {
                break;
            }
            uint8_t *pw_buf = NULL;
            if (pw_len > 0) {
                pw_buf = (uint8_t *)malloc(pw_len);
                if (pw_buf == NULL || fread(pw_buf, 1, pw_len, fp) != pw_len) {
                    free(pw_buf);
                    break;
                }
            }
            if (st != NULL && p < (uint32_t)st->aux_writes_cap) {
                texeditor_buf_set(&st->old_aux_writes[p], pw_buf, pw_len);
                st->has_old_aux_writes[p] = 1;
            }
            free(pw_buf);
        }
    }

    uint32_t num_imgs = 0;
    if (fread(&num_imgs, sizeof(num_imgs), 1, fp) == 1) {
        for (uint32_t i = 0; i < num_imgs && i < TEXEDITOR_MAX_IMG_CACHE; i++) {
            texeditor_img_cache_entry_t entry;
            if (fread(&entry, sizeof(entry), 1, fp) != 1) {
                break;
            }
            entry.hit_count = 0;
            texeditor_img_cache_register(&entry);
        }
    }
}

static void texeditor_load_state_file(const char *path)
{
    if (path == NULL || path[0] == '\0') {
        return;
    }
    FILE *fp = fopen(path, "rb");
    if (fp == NULL) {
        return;
    }
    texeditor_load_state_fp(fp);
    fclose(fp);
}

static void texeditor_save_state_fp(FILE *fp)
{
    if (fp == NULL) {
        return;
    }
    uint32_t magic = TEXEDITOR_STATE_FILE_MAGIC;
    uint32_t num_streams = 0;
    for (int i = 0; i < TEXEDITOR_MAX_AUX_STREAMS; i++) {
        if (texeditor_aux_streams[i].in_use) {
            num_streams++;
        }
    }
    fwrite(&magic, sizeof(magic), 1, fp);
    fwrite(&num_streams, sizeof(num_streams), 1, fp);

    uint32_t max_p = (uint32_t)texeditor_max_shipped_page;
    for (int i = 0; i < TEXEDITOR_MAX_AUX_STREAMS; i++) {
        texeditor_aux_stream_t *st = &texeditor_aux_streams[i];
        if (!st->in_use) {
            continue;
        }
        uint32_t snap_len = (uint32_t)st->read_snapshot.len;
        fwrite(st->name, sizeof(st->name), 1, fp);
        fwrite(&snap_len, sizeof(snap_len), 1, fp);
        if (snap_len > 0 && st->read_snapshot.data != NULL) {
            fwrite(st->read_snapshot.data, 1, snap_len, fp);
        }
        fwrite(&max_p, sizeof(max_p), 1, fp);
        for (uint32_t p = 1; p <= max_p; p++) {
            uint32_t pw_len = (p < (uint32_t)st->aux_writes_cap) ? (uint32_t)st->aux_writes[p].len : 0U;
            fwrite(&pw_len, sizeof(pw_len), 1, fp);
            if (pw_len > 0 && st->aux_writes[p].data != NULL) {
                fwrite(st->aux_writes[p].data, 1, pw_len, fp);
            }
        }
    }

    uint32_t num_imgs = (uint32_t)texeditor_img_cache_count;
    fwrite(&num_imgs, sizeof(num_imgs), 1, fp);
    for (int i = 0; i < texeditor_img_cache_count; i++) {
        fwrite(&texeditor_img_cache[i], sizeof(texeditor_img_cache_entry_t), 1, fp);
    }
    fflush(fp);
}

static void texeditor_save_state_file(const char *path)
{
    if (path == NULL || path[0] == '\0') {
        return;
    }
    FILE *fp = fopen(path, "wb");
    if (fp == NULL) {
        return;
    }
    texeditor_save_state_fp(fp);
    fclose(fp);
}

#if TEXEDITOR_OS_WIN32
static void texeditor_print_json_escaped(const char *s)
{
    putchar('"');
    for (; s && *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '\\' || c == '"') {
            putchar('\\');
            putchar(c);
        } else if (c == '\n') {
            fputs("\\n", stdout);
        } else if (c == '\r') {
            fputs("\\r", stdout);
        } else if (c == '\t') {
            fputs("\\t", stdout);
        } else {
            putchar(c);
        }
    }
    putchar('"');
}
#endif

void texeditor_worker_reexec_if_needed(void)
{
    if (iniversion || !texeditor_is_worker_enabled()) {
        return;
    }
    int pass = 1;
    const char *pass_env = getenv("TEXEDITOR_WORKER_PASS");
    if (pass_env && *pass_env) {
        pass = atoi(pass_env);
        if (pass < 1) pass = 1;
    }
    int max_passes = 3;
    const char *max_env = getenv("TEXEDITOR_WORKER_MAX_PASSES");
    if (max_env && *max_env) {
        max_passes = atoi(max_env);
        if (max_passes < 1) max_passes = 1;
        if (max_passes > 5) max_passes = 5;
    }
    if (pass >= max_passes || texeditor_aux_all_converged()) {
        return;
    }

#if TEXEDITOR_OS_WASM
    const char *wasm_state_path = "/tmp/texeditor_vfs_state.bin";
    texeditor_save_state_file(wasm_state_path);
    printf("\n{\"event\":\"wasm_reexec\",\"pass\":%d,\"state_path\":\"%s\"}\n", pass + 1, wasm_state_path);
    fflush(stdout);
    fflush(stderr);
    emscripten_exit_with_live_runtime();
    return;
#elif TEXEDITOR_OS_WIN32
    char temp_dir[512];
    char state_path[768];
    texeditor_get_temp_dir(temp_dir, sizeof(temp_dir));
    snprintf(state_path, sizeof(state_path), "%s\\texeditor_vfs_state_%d_%d.bin",
             temp_dir, texeditor_getpid(), pass + 1);
    texeditor_save_state_file(state_path);
    printf("\n{\"event\":\"worker_reexec_request\",\"pass\":%d,\"state_path\":", pass + 1);
    texeditor_print_json_escaped(state_path);
    printf("}\n");
    fflush(stdout);
    fflush(stderr);
    exit(0);
#else
    if (texeditor_saved_argc <= 0 || texeditor_saved_argv == NULL || texeditor_saved_argv[0] == NULL) {
        return;
    }

    char tmpl[] = "/tmp/texeditor_vfs_XXXXXX";
    int fd = mkstemp(tmpl);
    if (fd < 0) {
        return;
    }
    unlink(tmpl); /* Zero disk residue: inode vanishes automatically on exit/close */
    fcntl(fd, F_SETFD, 0);

    int dup_fd = dup(fd);
    if (dup_fd < 0) {
        close(fd);
        return;
    }
    FILE *fp = fdopen(dup_fd, "wb");
    if (!fp) {
        close(dup_fd);
        close(fd);
        return;
    }
    texeditor_save_state_fp(fp);
    fclose(fp);
    lseek(fd, 0, SEEK_SET);

    char fd_buf[32];
    char pass_buf[16];
    snprintf(fd_buf, sizeof(fd_buf), "%d", fd);
    snprintf(pass_buf, sizeof(pass_buf), "%d", pass + 1);
    setenv("TEXEDITOR_VFS_STATE_FD", fd_buf, 1);
    setenv("TEXEDITOR_WORKER_PASS", pass_buf, 1);
    setenv("TEXEDITOR_AUX_MEMORY_ONLY", "1", 1);

    fflush(stdout);
    fflush(stderr);

    char exe_buf[4096];
    const char *exe_path = NULL;
#ifdef __APPLE__
    uint32_t exe_sz = (uint32_t)sizeof(exe_buf);
    if (_NSGetExecutablePath(exe_buf, &exe_sz) == 0) {
        exe_path = exe_buf;
    }
#elif defined(__linux__)
    ssize_t rlen = readlink("/proc/self/exe", exe_buf, sizeof(exe_buf) - 1);
    if (rlen > 0) {
        exe_buf[rlen] = '\0';
        exe_path = exe_buf;
    }
#endif
    if (exe_path != NULL) {
        execv(exe_path, texeditor_saved_argv);
    }
    execvp(texeditor_saved_argv[0], texeditor_saved_argv);
    close(fd);
#endif
}

/*
 * ============================================================================
 * 5. Engine Lifecycle Hooks
 * ============================================================================
 */

void texeditor_vfs_set_exec_args(int ac, char **av)
{
    if (texeditor_saved_argv != NULL || ac <= 0 || av == NULL) {
        return;
    }
    texeditor_saved_argc = ac;
    texeditor_saved_argv = (char **)calloc((size_t)ac + 1, sizeof(char *));
    if (texeditor_saved_argv != NULL) {
        for (int i = 0; i < ac; i++) {
            texeditor_saved_argv[i] = av[i] ? strdup(av[i]) : strdup("");
        }
        texeditor_saved_argv[ac] = NULL;
    }
}

void texeditor_vfs_on_start(void)
{
    texeditor_vfs_in_shipout = 0;
    if (iniversion) {
        return;
    }
    if (texeditor_saved_argv == NULL && argc > 0 && argv != NULL) {
        texeditor_vfs_set_exec_args(argc, argv);
    }
#if TEXEDITOR_OS_POSIX
    const char *state_fd_str = getenv("TEXEDITOR_VFS_STATE_FD");
    if (state_fd_str != NULL && state_fd_str[0] != '\0') {
        int fd = atoi(state_fd_str);
        unsetenv("TEXEDITOR_VFS_STATE_FD");
        if (fd >= 0) {
            lseek(fd, 0, SEEK_SET);
            FILE *fp = fdopen(fd, "rb");
            if (fp != NULL) {
                texeditor_load_state_fp(fp);
                fclose(fp);
            } else {
                close(fd);
            }
        }
        return;
    }
#endif
    const char *state_path = getenv("TEXEDITOR_VFS_STATE");
    if (state_path != NULL && state_path[0] != '\0') {
        texeditor_load_state_file(state_path);
    }
}

void texeditor_vfs_on_shipout_begin(boolean shipping_page)
{
    texeditor_vfs_in_shipout = shipping_page ? 1 : 0;
    if (shipping_page && !iniversion) {
        int next_p = (int)totalpages + 1;
        if (next_p >= 1 && next_p < TEXEDITOR_MAX_AUX_PAGES) {
            for (int i = 0; i < TEXEDITOR_MAX_AUX_STREAMS; i++) {
                texeditor_aux_stream_t *st = &texeditor_aux_streams[i];
                if (st->in_use && st->was_opened_out && next_p < st->aux_writes_cap) {
                    st->aux_writes[next_p].len = 0;
                }
            }
        }
    }
}

void texeditor_vfs_on_shipout_end(boolean shipping_page)
{
    texeditor_vfs_in_shipout = 0;
    if (!shipping_page || iniversion) {
        return;
    }
    int p = (int)totalpages;
    if (p < 1 || p >= TEXEDITOR_MAX_AUX_PAGES) {
        return;
    }
    if (p > texeditor_max_shipped_page) {
        texeditor_max_shipped_page = p;
    }
    texeditor_shipped_since_last_output = 1;

    /* Evaluate per-page convergence: aux_writes[P] == old_aux_writes[P] (and imm_writes[P-1]) */
    int all_conv = 1;
    for (int i = 0; i < TEXEDITOR_MAX_AUX_STREAMS; i++) {
        texeditor_aux_stream_t *st = &texeditor_aux_streams[i];
        if (!st->in_use || !st->was_opened_out) {
            continue;
        }
        if (!texeditor_aux_ensure_page_cap(st, p)) {
            all_conv = 0;
            continue;
        }
        const texeditor_buf_t *cur = &st->aux_writes[p];
        const texeditor_buf_t *old = &st->old_aux_writes[p];
        int conv = 0;
        if (st->has_old_aux_writes[p] || texeditor_has_loaded_prev_state) {
            conv = (cur->len == old->len &&
                    (cur->len == 0 || memcmp(cur->data, old->data, cur->len) == 0)) ? 1 : 0;
        } else {
            /* First pass with no prior state: converged only if page emitted no delayed writes */
            conv = (cur->len == 0) ? 1 : 0;
        }
        if (conv && st->has_old_imm_writes[p - 1]) {
            const texeditor_buf_t *icur = &st->imm_writes[p - 1];
            const texeditor_buf_t *iold = &st->old_imm_writes[p - 1];
            if (icur->len != iold->len ||
                (icur->len > 0 && memcmp(icur->data, iold->data, icur->len) != 0)) {
                conv = 0;
            }
        }
        st->page_converged[p] = (uint8_t)conv;
        /* Clear next page's immediate-write accumulator before continuing forward */
        st->imm_writes[p].len = 0;
        if (!conv) {
            all_conv = 0;
        }
    }
    texeditor_page_all_converged[p] = (uint8_t)all_conv;
}

void texeditor_vfs_on_after_output(void)
{
    if (iniversion || !texeditor_shipped_since_last_output) {
        return;
    }
    texeditor_shipped_since_last_output = 0;

    if (texeditor_page_cursor_count < TEXEDITOR_MAX_AUX_PAGES) {
        texeditor_page_cursor_t *pc = &texeditor_page_cursors[texeditor_page_cursor_count++];
        pc->page_num = (int)totalpages;
        pc->src_line = (int)line;
        int slot = -1;
        if (curinput.statefield != 0) {
            int cand = (int)curinput.indexfield;
            if (cand >= 1 && cand < TEXEDITOR_MAX_IN_OPEN && texeditor_vfs_input_slots[cand].active) {
                slot = cand;
            }
        }
        if (slot < 0) {
            int max_s = (int)inopen;
            if (max_s >= TEXEDITOR_MAX_IN_OPEN) {
                max_s = TEXEDITOR_MAX_IN_OPEN - 1;
            }
            for (int s = max_s; s >= 1; s--) {
                if (texeditor_vfs_input_slots[s].active) {
                    slot = s;
                    break;
                }
            }
        }
        pc->input_slot = slot;
        if (slot >= 1 && slot < TEXEDITOR_MAX_IN_OPEN && texeditor_vfs_input_slots[slot].active) {
            pc->vfs_file_idx = texeditor_vfs_input_slots[slot].vfs_file_idx;
            pc->byte_offset = texeditor_vfs_input_slots[slot].byte_offset;
            pc->line_start_offset = texeditor_vfs_input_slots[slot].line_start_offset;
        } else {
            pc->vfs_file_idx = -1;
            pc->byte_offset = 0;
            pc->line_start_offset = 0;
        }
    }
}

void texeditor_vfs_on_finish(void)
{
    if (iniversion) {
        return;
    }

    /* Finalize any auxiliary streams that have not yet been closed */
    texeditor_vfs_finalize_all_aux();

    const char *state_path = getenv("TEXEDITOR_VFS_STATE");
    if (state_path != NULL && state_path[0] != '\0') {
        texeditor_save_state_file(state_path);
    }

    if (!texeditor_is_vfs_report_enabled()) {
        return;
    }

    fprintf(stderr, "\n");
    fprintf(stderr, "====================================================================================================\n");
    fprintf(stderr, " TeXEditor Milestone 2 Report — In-Memory VFS, Partitioned .aux & Image Bounding-Box Cache\n");
    fprintf(stderr, "====================================================================================================\n");

    if (texeditor_vfs_selftest_ran) {
        fprintf(stderr, " [VFS-SELFTEST] %s: O(1) byte_offset seek/rewind & in-memory buffer patch verified\n",
                texeditor_vfs_selftest_passed ? "PASS" : "FAIL");
    }
    if (texeditor_vfs_replace_applied > 0) {
        fprintf(stderr, " [VFS-EDIT]     Applied %d in-memory text replacement(s) via TEXEDITOR_VFS_REPLACE\n",
                texeditor_vfs_replace_applied);
    }

    fprintf(stderr, "\n--- 1. In-Memory VFS Files (%d buffered, %d total line reads) ---\n",
            texeditor_vfs_file_count, texeditor_vfs_total_line_reads);
    for (int i = 0; i < texeditor_vfs_file_count; i++) {
        const texeditor_vfs_file_t *vf = &texeditor_vfs_files[i];
        if (!vf->in_use) {
            continue;
        }
        fprintf(stderr, "  VFS[%d] %-28s | %8zu bytes | opens=%-2d | line_reads=%-5d | kind=%s\n",
                i, vf->name, vf->len, vf->open_count, vf->line_reads,
                vf->is_aux_snapshot ? "AUX-SNAPSHOT" : "TEX-SOURCE");
    }

    fprintf(stderr, "\n--- 2. Per-Page Checkpoint VFS Cursors & Partitioned .aux Convergence ---\n");
    fprintf(stderr, " %4s | %8s | %14s | %14s | %14s | %12s\n",
            "Page", "Src Line", "VFS ByteOffset", "LineStartOff", "aux_writes[P]", "Aux Status");
    fprintf(stderr, "------+----------+----------------+----------------+----------------+--------------\n");
    for (int i = 0; i < texeditor_page_cursor_count; i++) {
        const texeditor_page_cursor_t *pc = &texeditor_page_cursors[i];
        int p = pc->page_num;
        size_t aux_bytes = 0;
        texeditor_aux_get_page_writes(p, &aux_bytes);
        int conv = texeditor_aux_page_converged(p);
        fprintf(stderr, " %4d | %8d | %14zu | %14zu | %8zu bytes | %s\n",
                p, pc->src_line, pc->byte_offset, pc->line_start_offset,
                aux_bytes, conv ? "CONVERGED" : "CHANGED");
    }
    fprintf(stderr, " Overall Cross-Reference Convergence: %s\n",
            texeditor_aux_all_converged() ? "ALL_CONVERGED" : "NEEDS_RERUN");

    fprintf(stderr, "\n--- 3. Image Bounding-Box Metadata Cache (hits=%d, misses=%d, entries=%d) ---\n",
            texeditor_img_cache_hits, texeditor_img_cache_misses, texeditor_img_cache_count);
    for (int i = 0; i < texeditor_img_cache_count; i++) {
        const texeditor_img_cache_entry_t *e = &texeditor_img_cache[i];
        fprintf(stderr, "  IMG[%d] %-24s | w_sp=%-9ld h_sp=%-9ld d_sp=%-4ld | pages=%-2ld | hits=%d\n",
                i, e->req_name, (long)e->width_sp, (long)e->height_sp, (long)e->depth_sp,
                (long)e->num_pages, e->hit_count);
    }
    fprintf(stderr, "====================================================================================================\n\n");
}
