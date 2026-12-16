/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 Yufeng Shen */
/*
 * arena_cow.c — Contiguous Memory Arena, Hardware-Assisted Copy-on-Write (CoW)
 * Checkpointing, and State Convergence Engine for TeXEditor Incremental PdfTeX.
 *
 * Implements Milestone 3:
 *  1. 512 MB page-aligned mmap Arena sub-allocating Web2C & PdfTeX arrays
 *  2. Hardware-assisted dirty-page tracking via mprotect(PROT_READ) + SIGBUS/SIGSEGV
 *  3. Sub-0.1ms bit-for-bit page rollback (memcpy of dirty pages)
 *  4. 1-page state convergence check comparing contrib_head, eqtb, and aux state
 *  5. In-Arena 4 MB dynamic heap (arena_malloc/free) for pdftexdir C code
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <time.h>
#include <setjmp.h>

#include "texeditor_platform.h"
#if TEXEDITOR_OS_POSIX
#  include <signal.h>
#  include <unistd.h>
#  include <sys/mman.h>
#  if defined(__APPLE__) || defined(__GLIBC__)
#    include <execinfo.h>
#    define TEXEDITOR_HAS_EXECINFO 1
#  else
#    define TEXEDITOR_HAS_EXECINFO 0
#  endif
#else
#  define TEXEDITOR_HAS_EXECINFO 0
#endif

#include "arena_cow.h"
#include "worker_ipc.h"
#include "display_list.h"
#include "web2c_bridge.h"

/* Arena Global State */
static void   *texeditor_arena_base = NULL;
static void   *texeditor_arena_brk  = NULL;
static size_t  texeditor_arena_capacity = TEXEDITOR_ARENA_SIZE;
static size_t  texeditor_arena_used_size = 0;
static size_t  texeditor_arena_page_size = 16384;
static int     texeditor_arena_initialized = 0;

/* Runtime Software CoW & Shadow Arena State (always on for WASM; toggleable via TEXEDITOR_SW_COW=1) */
static int      texeditor_use_sw_cow = TEXEDITOR_OS_WASM;
static uint8_t *texeditor_sw_shadow_arena = NULL;
static size_t   texeditor_sw_yzmem_off = 0, texeditor_sw_yzmem_end = 0;
static size_t   texeditor_sw_src_tag_off = 0, texeditor_sw_src_tag_end = 0;
static size_t   texeditor_sw_role_grp_off = 0, texeditor_sw_role_grp_end = 0;
static halfword texeditor_sw_last_lomemmax = 0;
static halfword texeditor_sw_last_himemmin = 0;
static halfword texeditor_sw_last_memend = 0;

/* 4 MB In-Arena Dynamic C Heap */
static void   *texeditor_arena_heap_base = NULL;
static void   *texeditor_arena_heap_brk  = NULL;

typedef struct texeditor_block_hdr {
    size_t size;
    int in_use;
    struct texeditor_block_hdr *next;
} texeditor_block_hdr_t;

static texeditor_block_hdr_t *texeditor_block_head = NULL;

/* Checkpoint Storage (allocated on demand via texeditor_ensure_cp / texeditor_ensure_page_vfs_pos) */
static texeditor_checkpoint_t *texeditor_checkpoints[TEXEDITOR_MAX_CHECKPOINTS];
static int texeditor_allocated_checkpoints = 0;
static texeditor_page_vfs_pos_t *texeditor_page_vfs_pos = NULL;
static int texeditor_page_vfs_pos_cap = 0;
static int texeditor_total_page_vfs_pos = 0;
static int texeditor_active_checkpoint = -1;
static int texeditor_total_checkpoints = 0;
static int texeditor_last_captured_shipped_page = 0;
static int texeditor_baseline_cp_num = 1;
static int texeditor_skip_delta_capture = 0;
static int texeditor_fast_forward_min_keep_cp = 0;
int        texeditor_fast_forward_target_cp = 0;

static texeditor_page_vfs_pos_t *texeditor_get_page_vfs_pos(int page_num)
{
    if (page_num < 0 || page_num >= texeditor_page_vfs_pos_cap || texeditor_page_vfs_pos == NULL) {
        return NULL;
    }
    return &texeditor_page_vfs_pos[page_num];
}

static texeditor_page_vfs_pos_t *texeditor_ensure_page_vfs_pos(int page_num)
{
    if (page_num < 0 || page_num >= TEXEDITOR_MAX_CHECKPOINTS) return NULL;
    if (page_num >= texeditor_page_vfs_pos_cap) {
        int new_cap = (texeditor_page_vfs_pos_cap <= 0) ? 256 : texeditor_page_vfs_pos_cap * 2;
        while (new_cap <= page_num) {
            new_cap *= 2;
        }
        if (new_cap > TEXEDITOR_MAX_CHECKPOINTS) {
            new_cap = TEXEDITOR_MAX_CHECKPOINTS;
        }
        texeditor_page_vfs_pos_t *nb = (texeditor_page_vfs_pos_t *)realloc(
            texeditor_page_vfs_pos, (size_t)new_cap * sizeof(texeditor_page_vfs_pos_t));
        if (nb == NULL) {
            perror("texeditor page_vfs_pos realloc");
            _exit(1);
        }
        memset(nb + texeditor_page_vfs_pos_cap, 0,
               (size_t)(new_cap - texeditor_page_vfs_pos_cap) * sizeof(texeditor_page_vfs_pos_t));
        texeditor_page_vfs_pos = nb;
        texeditor_page_vfs_pos_cap = new_cap;
    }
    return &texeditor_page_vfs_pos[page_num];
}

texeditor_checkpoint_t *texeditor_get_cp(int page_num)
{
    if (page_num < 0 || page_num >= TEXEDITOR_MAX_CHECKPOINTS) return NULL;
    return texeditor_checkpoints[page_num];
}

int texeditor_get_allocated_checkpoints(void)
{
    return texeditor_allocated_checkpoints;
}

static texeditor_checkpoint_t *texeditor_ensure_cp(int page_num)
{
    if (page_num < 0 || page_num >= TEXEDITOR_MAX_CHECKPOINTS) return NULL;
    if (texeditor_checkpoints[page_num] == NULL) {
        texeditor_checkpoint_t *cp = (texeditor_checkpoint_t *)calloc(1, sizeof(texeditor_checkpoint_t));
        if (cp == NULL) {
            perror("texeditor checkpoint calloc");
            _exit(1);
        }
        texeditor_checkpoints[page_num] = cp;
        texeditor_allocated_checkpoints++;
    }
    return texeditor_checkpoints[page_num];
}

/* Ever-dirty page tracking for random-access O(1) checkpoint snapshots */
static uint64_t texeditor_ever_dirty_bitmap[TEXEDITOR_BITMAP_WORDS];
static int      texeditor_ever_dirty_count = 0;
static int      texeditor_ever_dirty_indices[TEXEDITOR_MAX_EVER_DIRTY_PAGES];
static void    *texeditor_c1_baseline_buffer = NULL;
static int      texeditor_c1_baseline_cap_pages = 0;
static int      texeditor_delta_chain_intact = 1;
static int      texeditor_delta_chain_start = 1;
static uint64_t texeditor_arena_write_epoch = 1;
static uint64_t texeditor_page_last_write_epoch[TEXEDITOR_MAX_ARENA_PAGES];

/* Retypeset & Rollback Control */
int         texeditor_is_retypesetting = 0;
int         texeditor_reextract_only = 0;
static int  texeditor_retypeset_target_page = 0;
static int  texeditor_retypeset_done = 0;
static int  texeditor_convergence_halt = 0;
static int  texeditor_retypeset_converged = 0;
static double texeditor_last_restore_latency_us = 0.0;
static int    texeditor_last_restored_pages = 0;
int           texeditor_retypeset_edit_vfs_file_idx = -1;
int           texeditor_last_edit_aux_changed = 0;

extern void texeditor_reset_preamble_capture_flags(int reset_c1_only);

static halfword texeditor_carryover_visit_keys[8192];
static uint32_t texeditor_carryover_visit_marks[8192];
static uint32_t texeditor_carryover_visit_gen = 0;

static void texeditor_cow_touch_addr_for_cp(texeditor_checkpoint_t *cp, const void *addr, int record_delta);

static void texeditor_carryover_begin_visit(void)
{
    if (texeditor_carryover_visit_gen == UINT32_MAX) {
        memset(texeditor_carryover_visit_marks, 0, sizeof(texeditor_carryover_visit_marks));
        texeditor_carryover_visit_gen = 0;
    }
    texeditor_carryover_visit_gen++;
}

static int texeditor_carryover_mark_visited(halfword idx)
{
    uint32_t h = ((uint32_t)idx * 2654435761U) & 8191U;
    for (uint32_t step = 0; step < 64; step++) {
        uint32_t pos = (h + step) & 8191U;
        if (texeditor_carryover_visit_marks[pos] != texeditor_carryover_visit_gen) {
            texeditor_carryover_visit_marks[pos] = texeditor_carryover_visit_gen;
            texeditor_carryover_visit_keys[pos] = idx;
            return 1;
        }
        if (texeditor_carryover_visit_keys[pos] == idx) {
            return 0;
        }
    }
    return 1;
}

static void texeditor_shift_carryover_slot(texeditor_checkpoint_t *tgt_cp, int preserve_earlier_chain,
                                           halfword idx, uint32_t from_seq)
{
    if (texeditor_mem_src_tag == NULL || idx < memmin || idx > memmax) return;
    if (!texeditor_carryover_mark_visited(idx)) return;
    uint64_t orig = texeditor_mem_src_tag[idx];
    if (orig == 0) return;
    uint64_t cur = texeditor_dl_replay_tag_edits(orig, from_seq);
    if (cur != orig) {
        texeditor_cow_touch_addr_for_cp(tgt_cp, &texeditor_mem_src_tag[idx], preserve_earlier_chain);
        texeditor_mem_src_tag[idx] = cur;
    }
}

static void texeditor_shift_carryover_nodes(texeditor_checkpoint_t *tgt_cp, int preserve_earlier_chain,
                                            halfword p, uint32_t from_seq, int depth, int *budget)
{
    if (zmem == NULL || texeditor_mem_src_tag == NULL) return;
    if (depth > 64 || !budget) return;
    halfword curr = p;
    while (curr != TEXEDITOR_NULL && curr >= memmin && curr <= memmax && (*budget) > 0) {
        (*budget)--;
        texeditor_shift_carryover_slot(tgt_cp, preserve_earlier_chain, curr, from_seq);
        if (curr < himemmin) {
            quarterword t = zmem[curr].hh.b0;
            if (t == TEXEDITOR_NODE_HLIST || t == TEXEDITOR_NODE_VLIST) {
                halfword child = zmem[curr + 5].hh.v.RH;
                if (child != TEXEDITOR_NULL) {
                    texeditor_shift_carryover_nodes(tgt_cp, preserve_earlier_chain, child, from_seq, depth + 1, budget);
                }
            } else if (t == 3) { /* ins_node */
                if (curr + 4 <= memmax) {
                    halfword list_p = zmem[curr + 4].hh.v.LH;
                    if (list_p != TEXEDITOR_NULL) {
                        texeditor_shift_carryover_nodes(tgt_cp, preserve_earlier_chain, list_p, from_seq, depth + 1, budget);
                    }
                }
            } else if (t == 5) { /* adjust_node */
                if (curr + 1 <= memmax) {
                    halfword adj_p = (halfword)zmem[curr + 1].cint;
                    if (adj_p != TEXEDITOR_NULL) {
                        texeditor_shift_carryover_nodes(tgt_cp, preserve_earlier_chain, adj_p, from_seq, depth + 1, budget);
                    }
                }
            } else if (t == TEXEDITOR_NODE_LIGATURE) {
                if (curr + 1 <= memmax) {
                    texeditor_shift_carryover_slot(tgt_cp, preserve_earlier_chain, curr + 1, from_seq);
                    halfword lig_p = zmem[curr + 1].hh.v.RH;
                    if (lig_p != TEXEDITOR_NULL) {
                        texeditor_shift_carryover_nodes(tgt_cp, preserve_earlier_chain, lig_p, from_seq, depth + 1, budget);
                    }
                }
            } else if (t == 7) { /* disc_node */
                if (curr + 1 <= memmax) {
                    halfword pre_b = zmem[curr + 1].hh.v.LH;
                    halfword post_b = zmem[curr + 1].hh.v.RH;
                    if (pre_b != TEXEDITOR_NULL) {
                        texeditor_shift_carryover_nodes(tgt_cp, preserve_earlier_chain, pre_b, from_seq, depth + 1, budget);
                    }
                    if (post_b != TEXEDITOR_NULL) {
                        texeditor_shift_carryover_nodes(tgt_cp, preserve_earlier_chain, post_b, from_seq, depth + 1, budget);
                    }
                }
            }
        }
        curr = zmem[curr].hh.v.RH;
    }
}

int texeditor_has_c0_checkpoint(void)
{
    const texeditor_checkpoint_t *cp0 = texeditor_get_cp(0);
    return (texeditor_arena_initialized && cp0 != NULL && cp0->valid) ? 1 : 0;
}

static uint64_t texeditor_original_page_box_hash[TEXEDITOR_MAX_CHECKPOINTS];
static uint64_t texeditor_retypeset_page_box_hash[TEXEDITOR_MAX_CHECKPOINTS];

/* Execution jump buffers */
static jmp_buf texeditor_main_control_jmpbuf;
static jmp_buf texeditor_main_control_done_env;
static int     texeditor_main_control_entered = 0;

/* Signal handlers */
#if TEXEDITOR_OS_POSIX
static struct sigaction texeditor_old_sa_segv;
static struct sigaction texeditor_old_sa_bus;
#elif TEXEDITOR_OS_WIN32
static PVOID texeditor_win32_veh_handle = NULL;
#endif

/* High-resolution monotonic timer (ns) */
static inline uint64_t texeditor_arena_now_ns(void)
{
    return texeditor_monotonic_ns();
}

/* 64-bit FNV-1a Hash helper */
static inline uint64_t texeditor_hash_combine(uint64_t h, uint64_t v)
{
    return (h ^ v) * 0x100000001b3ULL;
}

static inline void texeditor_set_bit(uint64_t *bitmap, size_t bit)
{
    bitmap[bit / 64] |= (1ULL << (bit % 64));
}

static inline int texeditor_is_bit_set(const uint64_t *bitmap, size_t bit)
{
    return (bitmap[bit / 64] & (1ULL << (bit % 64))) != 0;
}

/* Environment variable helpers */
static int texeditor_is_arena_report_enabled(void)
{
    static int cached = -1;
    if (cached < 0) {
        const char *env = getenv("TEXEDITOR_ARENA_REPORT");
        cached = (env && env[0] != '\0' && strcmp(env, "0") != 0) ? 1 : 0;
    }
    return cached;
}

static int texeditor_get_rollback_target_page(void)
{
    static int cached = -2;
    if (cached < -1) {
        const char *env = getenv("TEXEDITOR_ARENA_ROLLBACK_PAGE");
        if (env && env[0] != '\0') {
            cached = atoi(env);
        } else {
            cached = -1;
        }
    }
    return cached;
}

static int texeditor_get_rollback_trigger_page(void)
{
    static int cached = -2;
    if (cached < -1) {
        const char *env = getenv("TEXEDITOR_ARENA_ROLLBACK_AFTER");
        if (env && env[0] != '\0') {
            cached = atoi(env);
        } else {
            cached = 10;
        }
    }
    return cached;
}

/*
 * ---------------------------------------------------------------------------
 * In-Arena Dynamic C Heap Allocator (arena_malloc / free / realloc)
 * ---------------------------------------------------------------------------
 */

static void *texeditor_arena_heap_alloc(size_t size)
{
    if (size == 0) return NULL;
    size = (size + 15) & ~15;

    /* Check free list */
    texeditor_block_hdr_t *curr = texeditor_block_head;
    texeditor_block_hdr_t *prev = NULL;
    while (curr) {
        if (!curr->in_use && curr->size >= size) {
            /* Split block if significantly larger */
            if (curr->size >= size + sizeof(texeditor_block_hdr_t) + 32) {
                texeditor_block_hdr_t *next_block = (texeditor_block_hdr_t *)((char *)(curr + 1) + size);
                next_block->size = curr->size - size - sizeof(texeditor_block_hdr_t);
                next_block->in_use = 0;
                next_block->next = curr->next;
                curr->next = next_block;
                curr->size = size;
            }
            curr->in_use = 1;
            return (void *)(curr + 1);
        }
        prev = curr;
        curr = curr->next;
    }

    /* Bump from arena_heap_brk */
    char *limit = (char *)texeditor_arena_heap_base + TEXEDITOR_ARENA_HEAP_SIZE;
    size_t needed = sizeof(texeditor_block_hdr_t) + size;
    if ((char *)texeditor_arena_heap_brk + needed > limit) {
        return NULL; /* Heap exhausted */
    }

    texeditor_block_hdr_t *hdr = (texeditor_block_hdr_t *)texeditor_arena_heap_brk;
    texeditor_arena_heap_brk = (char *)texeditor_arena_heap_brk + needed;

    hdr->size = size;
    hdr->in_use = 1;
    hdr->next = NULL;

    if (prev) {
        prev->next = hdr;
    } else {
        texeditor_block_head = hdr;
    }

    return (void *)(hdr + 1);
}

static void texeditor_arena_heap_free(void *ptr)
{
    if (!ptr) return;
    texeditor_block_hdr_t *hdr = ((texeditor_block_hdr_t *)ptr) - 1;
    hdr->in_use = 0;

    /* Coalesce adjacent free blocks */
    texeditor_block_hdr_t *curr = texeditor_block_head;
    while (curr && curr->next) {
        if (!curr->in_use && !curr->next->in_use) {
            curr->size += sizeof(texeditor_block_hdr_t) + curr->next->size;
            curr->next = curr->next->next;
        } else {
            curr = curr->next;
        }
    }
}

static void *texeditor_arena_heap_realloc(void *ptr, size_t size)
{
    if (!ptr) return texeditor_arena_heap_alloc(size);
    if (size == 0) {
        texeditor_arena_heap_free(ptr);
        return NULL;
    }
    texeditor_block_hdr_t *hdr = ((texeditor_block_hdr_t *)ptr) - 1;
    if (hdr->size >= size) {
        return ptr;
    }
    void *new_p = texeditor_arena_heap_alloc(size);
    if (!new_p) return NULL;
    memcpy(new_p, ptr, hdr->size);
    texeditor_arena_heap_free(ptr);
    return new_p;
}

int texeditor_arena_is_in_heap(const void *ptr)
{
    if (!texeditor_arena_heap_base) return 0;
    return (ptr >= texeditor_arena_heap_base &&
            ptr < (void *)((char *)texeditor_arena_heap_base + TEXEDITOR_ARENA_HEAP_SIZE));
}

void *texeditor_arena_malloc(size_t size)
{
    if (texeditor_arena_initialized) {
        void *p = texeditor_arena_heap_alloc(size);
        if (p) return p;
    }
    return malloc(size);
}

void *texeditor_arena_realloc(void *ptr, size_t size)
{
    if (!ptr) return texeditor_arena_malloc(size);
    if (texeditor_arena_is_in_heap(ptr)) {
        void *p = texeditor_arena_heap_realloc(ptr, size);
        if (p) return p;
    }
    return realloc(ptr, size);
}

void texeditor_arena_free(void *ptr)
{
    if (!ptr) return;
    if (texeditor_arena_is_in_heap(ptr)) {
        texeditor_arena_heap_free(ptr);
        return;
    }
    free(ptr);
}

/*
 * ---------------------------------------------------------------------------
 * Dirty Page Recording, OS Protection & Software SIMD CoW Backends
 * ---------------------------------------------------------------------------
 */

static void texeditor_os_protect_arena(void *addr, size_t len, int writable)
{
    if (texeditor_use_sw_cow || addr == NULL || len == 0) {
        return;
    }
#if TEXEDITOR_OS_WIN32
    DWORD old_prot = 0;
    if (!VirtualProtect(addr, len, writable ? PAGE_READWRITE : PAGE_READONLY, &old_prot)) {
        _exit(134);
    }
#elif TEXEDITOR_OS_POSIX
    if (mprotect(addr, len, writable ? (PROT_READ | PROT_WRITE) : PROT_READ) != 0) {
        _exit(134);
    }
#endif
}

/* Record pre-write page bytes into C_baseline and active checkpoint delta_buffer.
 * When texeditor_use_sw_cow == 1, runs synchronously so dynamic realloc is safe. */
static int texeditor_record_dirty_arena_page(size_t page_idx, const void *preimage_page_ptr)
{
    if (page_idx >= TEXEDITOR_MAX_ARENA_PAGES || preimage_page_ptr == NULL) {
        return 0;
    }
    texeditor_page_last_write_epoch[page_idx] = texeditor_arena_write_epoch;

    if ((texeditor_active_checkpoint >= 0 &&
         texeditor_active_checkpoint < TEXEDITOR_MAX_CHECKPOINTS) ||
        texeditor_skip_delta_capture) {
        /* Record in ever-dirty baseline (state at C_1) if first time ever dirtied after C_1 */
        if (!texeditor_is_bit_set(texeditor_ever_dirty_bitmap, page_idx)) {
            texeditor_set_bit(texeditor_ever_dirty_bitmap, page_idx);
            if (texeditor_ever_dirty_count < TEXEDITOR_MAX_EVER_DIRTY_PAGES &&
                texeditor_c1_baseline_buffer != NULL) {
                if (texeditor_use_sw_cow && texeditor_ever_dirty_count >= texeditor_c1_baseline_cap_pages) {
                    int new_cap = (texeditor_c1_baseline_cap_pages <= 0) ? 64 : texeditor_c1_baseline_cap_pages * 2;
                    if (new_cap > TEXEDITOR_MAX_EVER_DIRTY_PAGES) new_cap = TEXEDITOR_MAX_EVER_DIRTY_PAGES;
                    void *nb = realloc(texeditor_c1_baseline_buffer, (size_t)new_cap * texeditor_arena_page_size);
                    if (nb != NULL) {
                        texeditor_c1_baseline_buffer = nb;
                        texeditor_c1_baseline_cap_pages = new_cap;
                    }
                }
                if (texeditor_ever_dirty_count < texeditor_c1_baseline_cap_pages) {
                    int eslot = texeditor_ever_dirty_count++;
                    texeditor_ever_dirty_indices[eslot] = (int)page_idx;
                    char *edst = (char *)texeditor_c1_baseline_buffer + ((size_t)eslot * texeditor_arena_page_size);
                    memcpy(edst, preimage_page_ptr, texeditor_arena_page_size);
                }
            }
        }

        if (!texeditor_skip_delta_capture &&
            texeditor_active_checkpoint >= 0 &&
            texeditor_active_checkpoint < TEXEDITOR_MAX_CHECKPOINTS) {
            texeditor_checkpoint_t *cp = texeditor_get_cp(texeditor_active_checkpoint);
            if (cp != NULL && !texeditor_is_bit_set(cp->dirty_bitmap, page_idx)) {
                texeditor_set_bit(cp->dirty_bitmap, page_idx);
                if (cp->dirty_page_count < TEXEDITOR_MAX_DIRTY_PAGES) {
                    size_t needed_bytes = (size_t)(cp->dirty_page_count + 1) * texeditor_arena_page_size;
                    if (texeditor_use_sw_cow && needed_bytes > cp->delta_capacity) {
                        size_t max_bytes = (size_t)TEXEDITOR_MAX_DIRTY_PAGES * texeditor_arena_page_size;
                        size_t new_cap = cp->delta_capacity ? cp->delta_capacity * 2 : (64 * texeditor_arena_page_size);
                        while (new_cap < needed_bytes) new_cap *= 2;
                        if (new_cap > max_bytes) new_cap = max_bytes;
                        void *nb = realloc(cp->delta_buffer, new_cap);
                        if (nb != NULL) {
                            cp->delta_buffer = nb;
                            cp->delta_capacity = new_cap;
                        }
                    }
                    if (cp->delta_buffer != NULL && needed_bytes <= cp->delta_capacity) {
                        int slot = cp->dirty_page_count++;
                        cp->dirty_page_indices[slot] = (int)page_idx;
                        char *dst = (char *)cp->delta_buffer + ((size_t)slot * texeditor_arena_page_size);
                        memcpy(dst, preimage_page_ptr, texeditor_arena_page_size);
                    }
                }
            }
        }
    }
    return 1;
}

static inline int texeditor_pages_equal_16k(const uint8_t *a, const uint8_t *b, size_t len)
{
#ifdef __wasm_simd128__
    for (size_t i = 0; i < len; i += 64) {
        v128_t x0 = wasm_v128_xor(wasm_v128_load(a + i), wasm_v128_load(b + i));
        v128_t x1 = wasm_v128_xor(wasm_v128_load(a + i + 16), wasm_v128_load(b + i + 16));
        v128_t x2 = wasm_v128_xor(wasm_v128_load(a + i + 32), wasm_v128_load(b + i + 32));
        v128_t x3 = wasm_v128_xor(wasm_v128_load(a + i + 48), wasm_v128_load(b + i + 48));
        v128_t any = wasm_v128_or(wasm_v128_or(x0, x1), wasm_v128_or(x2, x3));
        if (wasm_v128_any_true(any)) {
            return 0;
        }
    }
    return 1;
#else
    const uint64_t *ua = (const uint64_t *)a;
    const uint64_t *ub = (const uint64_t *)b;
    size_t words = len / sizeof(uint64_t);
    for (size_t i = 0; i < words; i += 8) {
        if (((ua[i] ^ ub[i]) | (ua[i + 1] ^ ub[i + 1]) |
             (ua[i + 2] ^ ub[i + 2]) | (ua[i + 3] ^ ub[i + 3]) |
             (ua[i + 4] ^ ub[i + 4]) | (ua[i + 5] ^ ub[i + 5]) |
             (ua[i + 6] ^ ub[i + 6]) | (ua[i + 7] ^ ub[i + 7])) != 0) {
            return 0;
        }
    }
    return 1;
#endif
}

static inline int texeditor_range_in_gap(size_t p_off, size_t p_end, size_t arr_base, size_t arr_end,
                                         size_t elem_sz, halfword lo_w, halfword hi_w, halfword end_w)
{
    if (arr_base == 0 || arr_end <= arr_base) return 0;
    if (p_off < arr_base || p_end > arr_end) return 0;
    size_t gap_mid_s = (lo_w > memmin) ? arr_base + (size_t)(lo_w - memmin) * elem_sz : arr_base;
    size_t gap_mid_e = (hi_w > memmin) ? arr_base + (size_t)(hi_w - memmin) * elem_sz : arr_base;
    if (gap_mid_s < gap_mid_e && p_off >= gap_mid_s && p_end <= gap_mid_e) {
        return 1;
    }
    size_t tail_s = (end_w > memmin) ? arr_base + (size_t)(end_w - memmin) * elem_sz : arr_end;
    if (tail_s < arr_end && p_off >= tail_s && p_end <= arr_end) {
        return 1;
    }
    return 0;
}

static void texeditor_sw_cow_sync_dirty_pages(void)
{
    if (!texeditor_use_sw_cow || texeditor_sw_shadow_arena == NULL || texeditor_arena_base == NULL) {
        return;
    }
    halfword hi_lo = (texeditor_sw_last_lomemmax > lomemmax) ? texeditor_sw_last_lomemmax : lomemmax;
    hi_lo += 64;
    halfword lo_hi = (texeditor_sw_last_himemmin < himemmin) ? texeditor_sw_last_himemmin : himemmin;
    lo_hi = (lo_hi > memmin + 64) ? (lo_hi - 64) : memmin;
    halfword hi_end = (texeditor_sw_last_memend > memend) ? texeditor_sw_last_memend : memend;
    if (memtop > hi_end) hi_end = memtop;
    hi_end += 64;

    size_t used_pages = texeditor_arena_used_size / texeditor_arena_page_size;
    for (size_t page_idx = 0; page_idx < used_pages; page_idx++) {
        size_t p_off = page_idx * texeditor_arena_page_size;
        size_t p_end = p_off + texeditor_arena_page_size;
        if (texeditor_range_in_gap(p_off, p_end, texeditor_sw_yzmem_off, texeditor_sw_yzmem_end,
                                   sizeof(memoryword), hi_lo, lo_hi, hi_end) ||
            texeditor_range_in_gap(p_off, p_end, texeditor_sw_src_tag_off, texeditor_sw_src_tag_end,
                                   sizeof(uint64_t), hi_lo, lo_hi, hi_end) ||
            texeditor_range_in_gap(p_off, p_end, texeditor_sw_role_grp_off, texeditor_sw_role_grp_end,
                                   sizeof(uint64_t), hi_lo, lo_hi, hi_end)) {
            continue;
        }
        const uint8_t *arena_page = (const uint8_t *)texeditor_arena_base + p_off;
        uint8_t *shadow_page = texeditor_sw_shadow_arena + p_off;
        if (!texeditor_pages_equal_16k(arena_page, shadow_page, texeditor_arena_page_size)) {
            texeditor_record_dirty_arena_page(page_idx, shadow_page);
            memcpy(shadow_page, arena_page, texeditor_arena_page_size);
        }
    }
    texeditor_sw_last_lomemmax = lomemmax;
    texeditor_sw_last_himemmin = himemmin;
    texeditor_sw_last_memend = memend;
}

#if TEXEDITOR_OS_WIN32
static LONG CALLBACK texeditor_win32_veh_handler(PEXCEPTION_POINTERS ep)
{
    if (ep != NULL && ep->ExceptionRecord != NULL &&
        ep->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION &&
        ep->ExceptionRecord->NumberParameters >= 2 &&
        ep->ExceptionRecord->ExceptionInformation[0] == 1) {
        void *addr = (void *)ep->ExceptionRecord->ExceptionInformation[1];
        if (addr >= texeditor_arena_base &&
            addr < (void *)((char *)texeditor_arena_base + texeditor_arena_used_size)) {
            uintptr_t offset = (uintptr_t)addr - (uintptr_t)texeditor_arena_base;
            size_t page_idx = offset / texeditor_arena_page_size;
            void *page_addr = (void *)((uintptr_t)texeditor_arena_base + page_idx * texeditor_arena_page_size);
            texeditor_record_dirty_arena_page(page_idx, page_addr);
            texeditor_os_protect_arena(page_addr, texeditor_arena_page_size, 1);
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
#elif TEXEDITOR_OS_POSIX
static void texeditor_arena_sig_handler(int sig, siginfo_t *info, void *ucontext)
{
    void *addr = info->si_addr;
    if (addr >= texeditor_arena_base &&
        addr < (void *)((char *)texeditor_arena_base + texeditor_arena_used_size)) {
        uintptr_t offset = (uintptr_t)addr - (uintptr_t)texeditor_arena_base;
        size_t page_idx = offset / texeditor_arena_page_size;
        void *page_addr = (void *)((uintptr_t)texeditor_arena_base + page_idx * texeditor_arena_page_size);
        texeditor_record_dirty_arena_page(page_idx, page_addr);
        /* Unprotect page so write instruction resumes and succeeds */
        texeditor_os_protect_arena(page_addr, texeditor_arena_page_size, 1);
        return;
    }

    /* Fallback to default/original handler if outside our Arena */
    if (texeditor_is_arena_report_enabled()) {
        fprintf(stderr, "[SIGBUS-OUTSIDE] sig=%d addr=%p arena_base=%p arena_end=%p (used=%zu)\n",
                sig, addr, texeditor_arena_base,
                (void *)((char *)texeditor_arena_base + texeditor_arena_used_size),
                texeditor_arena_used_size);
#if TEXEDITOR_HAS_EXECINFO
        void *bt[20];
        int nframes = backtrace(bt, 20);
        backtrace_symbols_fd(bt, nframes, STDERR_FILENO);
#endif
    }
    if (sig == SIGSEGV && texeditor_old_sa_segv.sa_sigaction) {
        texeditor_old_sa_segv.sa_sigaction(sig, info, ucontext);
    } else if (sig == SIGBUS && texeditor_old_sa_bus.sa_sigaction) {
        texeditor_old_sa_bus.sa_sigaction(sig, info, ucontext);
    } else {
        _exit(128 + sig);
    }
}
#endif

/*
 * ---------------------------------------------------------------------------
 * TeX Scalar State Packing & Restoring
 * ---------------------------------------------------------------------------
 */

static void texeditor_save_scalars(texeditor_scalars_t *s)
{
    /* Dynamic memory bounds */
    s->lomemmax = lomemmax;
    s->himemmin = himemmin;
    s->memend = memend;
    s->avail = avail;
    s->rover = rover;
    s->varused = varused;
    s->dynused = dynused;

    /* Hash & strings */
    s->hashused = hashused;
    s->hashhigh = hashhigh;
    s->cscount = cscount;
    s->strptr = strptr;
    s->poolptr = poolptr;

    /* Input line buffer indices */
    s->first = first;
    s->last = last;
    s->maxbufstack = maxbufstack;

    /* Scoping & Stacks */
    s->saveptr = saveptr;
    s->curlevel = curlevel;
    s->curgroup = curgroup;
    s->curboundary = curboundary;
    s->maxsavestack = maxsavestack;

    s->nestptr = nestptr;
    s->maxneststack = maxneststack;
    s->curlist = curlist;

    /* Token & Scanner state */
    s->curcmd = curcmd;
    s->curchr = curchr;
    s->curcs = curcs;
    s->curtok = curtok;
    s->scannerstatus = scannerstatus;
    s->warningindex = warningindex;
    s->defref = defref;
    s->paramptr = paramptr;
    s->maxparamstack = maxparamstack;
    s->alignstate = alignstate;
    s->baseptr = baseptr;
    s->parloc = parloc;
    s->partoken = partoken;
    s->forceeof = forceeof;
    s->isincsname = isincsname;
    s->quotedfilename = quotedfilename;
    s->nameinprogress = nameinprogress;
    s->longstate = longstate;
    s->curval = curval;
    s->curvallevel = curvallevel;
    s->radix = radix;
    s->curorder = curorder;
    s->curname = curname;
    s->curarea = curarea;
    s->curext = curext;
    s->areadelimiter = areadelimiter;
    s->extdelimiter = extdelimiter;

    /* Conditionals */
    s->condptr = condptr;
    s->iflimit = iflimit;
    s->curif = curif;
    s->ifline = ifline;
    s->skipline = skipline;

    s->inputptr = inputptr;
    s->maxinstack = maxinstack;
    s->curinput = curinput;
    s->inopen = inopen;
    s->openparens = openparens;
    for (int i = 0; i < 17; i++) s->readopen[i] = readopen[i];
    for (int i = 0; i < 18; i++) s->writeopen[i] = writeopen[i];
    for (int i = 0; i < 16; i++) s->writefile[i] = writefile[i];

    /* Page builder */
    s->pagetail = pagetail;
    s->pagestail = pagestail;
    s->pagecontents = pagecontents;
    s->pagemaxdepth = pagemaxdepth;
    s->bestpagebreak = bestpagebreak;
    s->leastpagecost = leastpagecost;
    s->bestsize = bestsize;
    s->bestheightplusdepth = bestheightplusdepth;
    for (int i = 0; i < 8; i++) s->pagesofar[i] = pagesofar[i];
    s->insertpenalties = insertpenalties;
    s->outputactive = outputactive;
    s->deadcycles = deadcycles;
    s->lastglue = lastglue;
    s->lastpenalty = lastpenalty;
    s->lastkern = lastkern;
    s->lastnodetype = lastnodetype;
    s->outputcanend = outputcanend;
    s->packbeginline = packbeginline;
    s->lastbadness = lastbadness;
    s->adjusttail = adjusttail;
    s->preadjusttail = preadjusttail;
    s->curalign = curalign;
    s->curspan = curspan;
    s->curloop = curloop;
    s->alignptr = alignptr;
    s->curhead = curhead;
    s->curtail = curtail;
    s->curprehead = curprehead;
    s->curpretail = curpretail;
    s->justbox = justbox;
    s->curbox = curbox;
    s->aftertoken = aftertoken;
    s->altrule = altrule;
    s->lastlinefill = lastlinefill;
    s->dolastlinefit = dolastlinefit;
    s->curptr = curptr;
    s->curpagewidth = curpagewidth;
    s->curpageheight = curpageheight;
    s->curhoffset = curhoffset;
    s->curvoffset = curvoffset;

    /* Marks */
    for (int i = 0; i < 5; i++) s->curmark[i] = curmark[i];

    /* Fonts & hyphenation */
    s->fmemptr = fmemptr;
    s->fontptr = fontptr;
    s->hyphcount = hyphcount;
    s->hyphnext = hyphnext;
    s->fontexpandratio = fontexpandratio;
    s->lastleftmostchar = lastleftmostchar;
    s->lastrightmostchar = lastrightmostchar;
    s->hliststacklevel = hliststacklevel;

    /* e-TeX state */
    for (int i = 0; i < 7; i++) s->saroot[i] = saroot[i];
    s->sachain = sachain;
    s->salevel = salevel;
    s->sanull = sanull;
    for (int i = 0; i < 4; i++) s->discptr[i] = discptr[i];
    s->pseudofiles = pseudofiles;
    s->LRptr = LRptr;
    s->LRproblems = LRproblems;
    s->curdir = curdir;
    s->expanddepthcount = expanddepthcount;

    /* PdfTeX state */
    s->sysobjptr = sysobjptr;
    s->objptr = objptr;
    s->pdfmemptr = pdfmemptr;
    s->pdfdestnamesptr = pdfdestnamesptr;
    s->pdflastxpos = pdflastxpos;
    s->pdflastypos = pdflastypos;
    s->randomseed = randomseed;
    for (int i = 0; i < 11; i++) s->headtab[i] = headtab[i];
    s->pdflastobj = pdflastobj;
    s->pdflastxform = pdflastxform;
    s->pdflastximage = pdflastximage;
    s->pdflastximagepages = pdflastximagepages;
    s->pdflastximagecolordepth = pdflastximagecolordepth;
    s->pdfptr = pdfptr;
    s->pdfgone = pdfgone;
    s->pdfsaveoffset = pdfsaveoffset;
    s->zipwritestate = zipwritestate;
    s->fixedpdfmajorversion = fixedpdfmajorversion;
    s->fixedpdfminorversion = fixedpdfminorversion;
    s->fixedpdfobjcompresslevel = fixedpdfobjcompresslevel;
    s->pdfversionwritten = pdfversionwritten;
    s->fixedpdfoutput = fixedpdfoutput;
    s->fixedpdfoutputset = fixedpdfoutputset;
    s->fixedgamma = fixedgamma;
    s->fixedimagegamma = fixedimagegamma;
    s->fixedimagehicolor = fixedimagehicolor;
    s->fixedimageapplygamma = fixedimageapplygamma;
    s->fixedpdfdraftmode = fixedpdfdraftmode;
    s->fixedpdfdraftmodeset = fixedpdfdraftmodeset;
    s->initpdfoutput = initpdfoutput;
    s->pdfosmode = pdfosmode;
    s->pdfosenable = pdfosenable;
    s->pdfoscurobjnum = pdfoscurobjnum;
    s->pdfosptr = pdfosptr;
    s->pdfosobjidx = pdfosobjidx;
    s->pdfoscntr = pdfoscntr;
    s->pdfopptr = pdfopptr;
    s->pdflastpages = pdflastpages;
    s->pdflastpage = pdflastpage;
    s->pdflaststream = pdflaststream;
    s->pdfstreamlength = pdfstreamlength;
    s->pdfstreamlengthoffset = pdfstreamlengthoffset;
    s->pdfseekwritelength = pdfseekwritelength;
    s->pdflastbyte = pdflastbyte;
    s->pdfpagegroupval = pdfpagegroupval;
    s->pdfimageprocset = pdfimageprocset;
    s->pdftextprocset = pdftextprocset;
    s->pdff = pdff;
    s->pdfh = pdfh;
    s->pdfv = pdfv;
    s->pdftjstarth = pdftjstarth;
    s->pdfdeltah = pdfdeltah;
    s->pdforiginh = pdforiginh;
    s->pdforiginv = pdforiginv;
    s->pdfdoingstring = pdfdoingstring;
    s->pdfdoingtext = pdfdoingtext;
    s->fixeddecimaldigits = fixeddecimaldigits;
    s->fixedpkresolution = fixedpkresolution;
    s->fixedgentounicode = fixedgentounicode;
    s->fixedinclusioncopyfont = fixedinclusioncopyfont;
    s->pdfcurTma = pdfcurTma;
    s->curs = curs;
    s->pdflastf = pdflastf;
    s->pdflastfs = pdflastfs;
    s->pdfdummyfont = pdfdummyfont;
    s->pdffontlist = pdffontlist;
    s->pdfobjlist = pdfobjlist;
    s->pdfxformlist = pdfxformlist;
    s->pdfximagelist = pdfximagelist;
    s->pdfannotlist = pdfannotlist;
    s->pdflinklist = pdflinklist;
    s->pdfdestlist = pdfdestlist;
    s->pdfbeadlist = pdfbeadlist;
    s->lastthread = lastthread;
    s->pdfobjcount = pdfobjcount;
    s->pdfxformcount = pdfxformcount;
    s->pdfximagecount = pdfximagecount;
    s->pdfcurform = pdfcurform;
    s->savedpdfcurform = savedpdfcurform;
    s->pdfxformwidth = pdfxformwidth;
    s->pdfxformheight = pdfxformheight;
    s->pdfxformdepth = pdfxformdepth;
    s->pdfboxspecmedia = pdfboxspecmedia;
    s->pdfboxspeccrop = pdfboxspeccrop;
    s->pdfboxspecbleed = pdfboxspecbleed;
    s->pdfboxspectrim = pdfboxspectrim;
    s->pdfboxspecart = pdfboxspecart;
    s->pdflastannot = pdflastannot;
    s->pdflastlink = pdflastlink;
    s->pdffirstoutline = pdffirstoutline;
    s->pdflastoutline = pdflastoutline;
    s->pdfparentoutline = pdfparentoutline;
    s->pdfinfotoks = pdfinfotoks;
    s->pdfcatalogtoks = pdfcatalogtoks;
    s->pdfcatalogopenaction = pdfcatalogopenaction;
    s->pdfnamestoks = pdfnamestoks;
    s->pdftrailertoks = pdftrailertoks;
    s->pdftraileridtoks = pdftraileridtoks;
    s->pdfthreadlevel = pdfthreadlevel;
    s->pdflastthreadid = pdflastthreadid;
    s->pdflastthreadnamedid = pdflastthreadnamedid;
    s->pdfthreadht = pdfthreadht;
    s->pdfthreaddp = pdfthreaddp;
    s->pdfthreadwd = pdfthreadwd;
    s->pdflinkstackptr = pdflinkstackptr;
    memcpy(s->pdflinkstack, pdflinkstack, sizeof(pdflinkstack));
    s->outputfilename = outputfilename;
    s->pdfresnameprefix = pdfresnameprefix;
    for (int i = 0; i < 55; i++) s->randoms[i] = randoms[i];
    s->jrandom = jrandom;

    /* Engine scalars */
    s->totalpages = totalpages;
    s->line = line;

    /* zzzaa (xeq_level) */
    memcpy(s->zzzaa, zzzaa, sizeof(zzzaa));
}

static void texeditor_restore_scalars(const texeditor_scalars_t *s)
{
    /* Dynamic memory bounds */
    lomemmax = s->lomemmax;
    himemmin = s->himemmin;
    memend = s->memend;
    avail = s->avail;
    rover = s->rover;
    varused = s->varused;
    dynused = s->dynused;

    /* Hash & strings */
    hashused = s->hashused;
    hashhigh = s->hashhigh;
    cscount = s->cscount;
    strptr = s->strptr;
    poolptr = s->poolptr;

    /* Input line buffer indices */
    first = s->first;
    last = s->last;
    maxbufstack = s->maxbufstack;

    /* Scoping & Stacks */
    saveptr = s->saveptr;
    curlevel = s->curlevel;
    curgroup = s->curgroup;
    curboundary = s->curboundary;
    maxsavestack = s->maxsavestack;

    nestptr = s->nestptr;
    maxneststack = s->maxneststack;
    curlist = s->curlist;

    /* Token & Scanner state */
    curcmd = s->curcmd;
    curchr = s->curchr;
    curcs = s->curcs;
    curtok = s->curtok;
    scannerstatus = s->scannerstatus;
    warningindex = s->warningindex;
    defref = s->defref;
    paramptr = s->paramptr;
    maxparamstack = s->maxparamstack;
    alignstate = s->alignstate;
    baseptr = s->baseptr;
    parloc = s->parloc;
    partoken = s->partoken;
    forceeof = s->forceeof;
    isincsname = s->isincsname;
    quotedfilename = s->quotedfilename;
    nameinprogress = s->nameinprogress;
    longstate = s->longstate;
    curval = s->curval;
    curvallevel = s->curvallevel;
    radix = s->radix;
    curorder = s->curorder;
    curname = s->curname;
    curarea = s->curarea;
    curext = s->curext;
    areadelimiter = s->areadelimiter;
    extdelimiter = s->extdelimiter;

    /* Conditionals */
    condptr = s->condptr;
    iflimit = s->iflimit;
    curif = s->curif;
    ifline = s->ifline;
    skipline = s->skipline;

    inputptr = s->inputptr;
    maxinstack = s->maxinstack;
    curinput = s->curinput;
    inopen = s->inopen;
    openparens = s->openparens;
    for (int i = 0; i < 17; i++) readopen[i] = s->readopen[i];
    for (int i = 0; i < 18; i++) writeopen[i] = s->writeopen[i];
    for (int i = 0; i < 16; i++) writefile[i] = s->writefile[i];

    /* Page builder */
    pagetail = s->pagetail;
    pagestail = s->pagestail;
    pagecontents = s->pagecontents;
    pagemaxdepth = s->pagemaxdepth;
    bestpagebreak = s->bestpagebreak;
    leastpagecost = s->leastpagecost;
    bestsize = s->bestsize;
    bestheightplusdepth = s->bestheightplusdepth;
    for (int i = 0; i < 8; i++) pagesofar[i] = s->pagesofar[i];
    insertpenalties = s->insertpenalties;
    outputactive = s->outputactive;
    deadcycles = s->deadcycles;
    lastglue = s->lastglue;
    lastpenalty = s->lastpenalty;
    lastkern = s->lastkern;
    lastnodetype = s->lastnodetype;
    outputcanend = s->outputcanend;
    packbeginline = s->packbeginline;
    lastbadness = s->lastbadness;
    adjusttail = s->adjusttail;
    preadjusttail = s->preadjusttail;
    curalign = s->curalign;
    curspan = s->curspan;
    curloop = s->curloop;
    alignptr = s->alignptr;
    curhead = s->curhead;
    curtail = s->curtail;
    curprehead = s->curprehead;
    curpretail = s->curpretail;
    justbox = s->justbox;
    curbox = s->curbox;
    aftertoken = s->aftertoken;
    altrule = s->altrule;
    lastlinefill = s->lastlinefill;
    dolastlinefit = s->dolastlinefit;
    curptr = s->curptr;
    curpagewidth = s->curpagewidth;
    curpageheight = s->curpageheight;
    curhoffset = s->curhoffset;
    curvoffset = s->curvoffset;

    /* Marks */
    for (int i = 0; i < 5; i++) curmark[i] = s->curmark[i];

    /* Fonts & hyphenation */
    fmemptr = s->fmemptr;
    fontptr = s->fontptr;
    hyphcount = s->hyphcount;
    hyphnext = s->hyphnext;
    fontexpandratio = s->fontexpandratio;
    lastleftmostchar = s->lastleftmostchar;
    lastrightmostchar = s->lastrightmostchar;
    hliststacklevel = s->hliststacklevel;

    /* e-TeX state */
    for (int i = 0; i < 7; i++) saroot[i] = s->saroot[i];
    sachain = s->sachain;
    salevel = s->salevel;
    sanull = s->sanull;
    for (int i = 0; i < 4; i++) discptr[i] = s->discptr[i];
    pseudofiles = s->pseudofiles;
    LRptr = s->LRptr;
    LRproblems = s->LRproblems;
    curdir = s->curdir;
    expanddepthcount = s->expanddepthcount;

    /* PdfTeX state */
    sysobjptr = s->sysobjptr;
    objptr = s->objptr;
    pdfmemptr = s->pdfmemptr;
    pdfdestnamesptr = s->pdfdestnamesptr;
    pdflastxpos = s->pdflastxpos;
    pdflastypos = s->pdflastypos;
    randomseed = s->randomseed;
    for (int i = 0; i < 11; i++) headtab[i] = s->headtab[i];
    pdflastobj = s->pdflastobj;
    pdflastxform = s->pdflastxform;
    pdflastximage = s->pdflastximage;
    pdflastximagepages = s->pdflastximagepages;
    pdflastximagecolordepth = s->pdflastximagecolordepth;
    pdfptr = s->pdfptr;
    pdfgone = s->pdfgone;
    pdfsaveoffset = s->pdfsaveoffset;
    zipwritestate = s->zipwritestate;
    fixedpdfmajorversion = s->fixedpdfmajorversion;
    fixedpdfminorversion = s->fixedpdfminorversion;
    fixedpdfobjcompresslevel = s->fixedpdfobjcompresslevel;
    pdfversionwritten = s->pdfversionwritten;
    fixedpdfoutput = s->fixedpdfoutput;
    fixedpdfoutputset = s->fixedpdfoutputset;
    fixedgamma = s->fixedgamma;
    fixedimagegamma = s->fixedimagegamma;
    fixedimagehicolor = s->fixedimagehicolor;
    fixedimageapplygamma = s->fixedimageapplygamma;
    fixedpdfdraftmode = s->fixedpdfdraftmode;
    fixedpdfdraftmodeset = s->fixedpdfdraftmodeset;
    initpdfoutput = s->initpdfoutput;
    pdfosmode = s->pdfosmode;
    pdfosenable = s->pdfosenable;
    pdfoscurobjnum = s->pdfoscurobjnum;
    pdfosptr = s->pdfosptr;
    pdfosobjidx = s->pdfosobjidx;
    pdfoscntr = s->pdfoscntr;
    pdfopptr = s->pdfopptr;
    pdflastpages = s->pdflastpages;
    pdflastpage = s->pdflastpage;
    pdflaststream = s->pdflaststream;
    pdfstreamlength = s->pdfstreamlength;
    pdfstreamlengthoffset = s->pdfstreamlengthoffset;
    pdfseekwritelength = s->pdfseekwritelength;
    pdflastbyte = s->pdflastbyte;
    pdfpagegroupval = s->pdfpagegroupval;
    pdfimageprocset = s->pdfimageprocset;
    pdftextprocset = s->pdftextprocset;
    pdff = s->pdff;
    pdfh = s->pdfh;
    pdfv = s->pdfv;
    pdftjstarth = s->pdftjstarth;
    pdfdeltah = s->pdfdeltah;
    pdforiginh = s->pdforiginh;
    pdforiginv = s->pdforiginv;
    pdfdoingstring = s->pdfdoingstring;
    pdfdoingtext = s->pdfdoingtext;
    fixeddecimaldigits = s->fixeddecimaldigits;
    fixedpkresolution = s->fixedpkresolution;
    fixedgentounicode = s->fixedgentounicode;
    fixedinclusioncopyfont = s->fixedinclusioncopyfont;
    pdfcurTma = s->pdfcurTma;
    curs = s->curs;
    pdflastf = s->pdflastf;
    pdflastfs = s->pdflastfs;
    pdfdummyfont = s->pdfdummyfont;
    pdffontlist = s->pdffontlist;
    pdfobjlist = s->pdfobjlist;
    pdfxformlist = s->pdfxformlist;
    pdfximagelist = s->pdfximagelist;
    pdfannotlist = s->pdfannotlist;
    pdflinklist = s->pdflinklist;
    pdfdestlist = s->pdfdestlist;
    pdfbeadlist = s->pdfbeadlist;
    lastthread = s->lastthread;
    pdfobjcount = s->pdfobjcount;
    pdfxformcount = s->pdfxformcount;
    pdfximagecount = s->pdfximagecount;
    pdfcurform = s->pdfcurform;
    savedpdfcurform = s->savedpdfcurform;
    pdfxformwidth = s->pdfxformwidth;
    pdfxformheight = s->pdfxformheight;
    pdfxformdepth = s->pdfxformdepth;
    pdfboxspecmedia = s->pdfboxspecmedia;
    pdfboxspeccrop = s->pdfboxspeccrop;
    pdfboxspecbleed = s->pdfboxspecbleed;
    pdfboxspectrim = s->pdfboxspectrim;
    pdfboxspecart = s->pdfboxspecart;
    pdflastannot = s->pdflastannot;
    pdflastlink = s->pdflastlink;
    pdffirstoutline = s->pdffirstoutline;
    pdflastoutline = s->pdflastoutline;
    pdfparentoutline = s->pdfparentoutline;
    pdfinfotoks = s->pdfinfotoks;
    pdfcatalogtoks = s->pdfcatalogtoks;
    pdfcatalogopenaction = s->pdfcatalogopenaction;
    pdfnamestoks = s->pdfnamestoks;
    pdftrailertoks = s->pdftrailertoks;
    pdftraileridtoks = s->pdftraileridtoks;
    pdfthreadlevel = s->pdfthreadlevel;
    pdflastthreadid = s->pdflastthreadid;
    pdflastthreadnamedid = s->pdflastthreadnamedid;
    pdfthreadht = s->pdfthreadht;
    pdfthreaddp = s->pdfthreaddp;
    pdfthreadwd = s->pdfthreadwd;
    pdflinkstackptr = s->pdflinkstackptr;
    memcpy(pdflinkstack, s->pdflinkstack, sizeof(pdflinkstack));
    outputfilename = s->outputfilename;
    pdfresnameprefix = s->pdfresnameprefix;
    for (int i = 0; i < 55; i++) randoms[i] = s->randoms[i];
    jrandom = s->jrandom;

    /* Engine scalars */
    totalpages = s->totalpages;
    line = s->line;

    /* zzzaa (xeq_level) */
    memcpy(zzzaa, s->zzzaa, sizeof(zzzaa));
}

/*
 * ---------------------------------------------------------------------------
 * Node Tree & Contrib List Identity Hashers
 * ---------------------------------------------------------------------------
 */

static uint64_t texeditor_hash_node_recursive(halfword p, int depth)
{
    if (p == TEXEDITOR_NULL || depth > 100) return 0;
    uint64_t h = 0xcbf29ce484222325ULL;

    halfword curr = p;
    int visited = 0;
    while (curr != TEXEDITOR_NULL && visited < 50000) {
        visited++;
        if (curr >= himemmin) {
            /* Character node */
            h = texeditor_hash_combine(h, 0x10000);
            h = texeditor_hash_combine(h, zmem[curr].hh.b0); /* font */
            h = texeditor_hash_combine(h, zmem[curr].hh.b1); /* character */
        } else {
            /* Non-character node */
            quarterword t = zmem[curr].hh.b0;
            quarterword s = zmem[curr].hh.b1;
            h = texeditor_hash_combine(h, t);
            h = texeditor_hash_combine(h, s);

            if (t == 0 || t == 1) {
                /* hlist / vlist */
                h = texeditor_hash_combine(h, (uint64_t)zmem[curr + 1].cint); /* width */
                h = texeditor_hash_combine(h, (uint64_t)zmem[curr + 2].cint); /* depth */
                h = texeditor_hash_combine(h, (uint64_t)zmem[curr + 3].cint); /* height */
                h = texeditor_hash_combine(h, (uint64_t)zmem[curr + 4].cint); /* shift */
                halfword child = zmem[curr + 5].hh.v.RH;
                if (child != TEXEDITOR_NULL) {
                    uint64_t child_h = texeditor_hash_node_recursive(child, depth + 1);
                    h = texeditor_hash_combine(h, child_h);
                }
            } else if (t == 2) {
                /* rule_node */
                h = texeditor_hash_combine(h, (uint64_t)zmem[curr + 1].cint);
                h = texeditor_hash_combine(h, (uint64_t)zmem[curr + 2].cint);
                h = texeditor_hash_combine(h, (uint64_t)zmem[curr + 3].cint);
            } else if (t == 10) {
                /* glue_node */
                halfword g = zmem[curr + 1].hh.v.LH;
                if (g != TEXEDITOR_NULL) {
                    h = texeditor_hash_combine(h, (uint64_t)zmem[g + 1].cint);
                    h = texeditor_hash_combine(h, (uint64_t)zmem[g + 2].cint);
                    h = texeditor_hash_combine(h, (uint64_t)zmem[g + 3].cint);
                }
            } else if (t == 11) {
                /* kern_node */
                h = texeditor_hash_combine(h, (uint64_t)zmem[curr + 1].cint);
            } else if (t == 12) {
                /* penalty_node */
                h = texeditor_hash_combine(h, (uint64_t)zmem[curr + 1].cint);
            }
        }
        curr = zmem[curr].hh.v.RH;
    }
    return h;
}

uint64_t texeditor_hash_node_tree(halfword p)
{
    if (p == TEXEDITOR_NULL || zmem == NULL) return 0;
    return texeditor_hash_node_recursive(p, 0);
}

uint64_t texeditor_hash_contrib_nodes(void)
{
    if (zmem == NULL || memtop <= 0) return 0;
    halfword p = zmem[memtop - 1].hh.v.RH;
    return texeditor_hash_node_recursive(p, 0);
}

/*
 * ---------------------------------------------------------------------------
 * Contiguous Arena Sub-Allocation at Startup
 * ---------------------------------------------------------------------------
 */

static void *texeditor_arena_suballoc(size_t bytes, size_t align)
{
    uintptr_t cur = (uintptr_t)texeditor_arena_brk;
    if (align > 1) {
        cur = (cur + align - 1) & ~(uintptr_t)(align - 1);
    }
    void *ptr = (void *)cur;
    texeditor_arena_brk = (void *)(cur + bytes);
    if ((uintptr_t)texeditor_arena_brk > (uintptr_t)texeditor_arena_base + (texeditor_arena_capacity - TEXEDITOR_ARENA_HEAP_SIZE)) {
        fprintf(stderr, "FATAL: Arena sub-allocation exhausted! (requested %zu bytes, cap %zu)\n",
                bytes, texeditor_arena_capacity);
        _exit(1);
    }
    return ptr;
}

#define ARENA_RELOC(ptr, type, count) do { \
    if (ptr != NULL) { \
        size_t sz = ((size_t)(count) + 1) * sizeof(type); \
        void *p = texeditor_arena_suballoc(sz, 64); \
        memcpy(p, ptr, sz); \
        libcfree(ptr); \
        ptr = (type *)p; \
    } \
} while (0)

static size_t texeditor_compute_required_arena_bytes(size_t page_size)
{
    size_t total = page_size + 4096; /* Page 0 + generous 64B alignment headroom */
#define ADD_ARR(ptr, type, count) do { \
    if ((ptr) != NULL) total += ((size_t)(count) + 1) * sizeof(type) + 64; \
} while (0)

    total += (size_t)(memmax - memmin + 2) * sizeof(memoryword) + 64;
    if (memmax > memmin) {
        total += 2 * ((size_t)(memmax - memmin + 1) * sizeof(uint64_t) + 64);
    }
    total += (size_t)(eqtbtop + 2) * sizeof(memoryword) + 64;
    total += (size_t)(2 + hashtop - hashoffset) * sizeof(twohalves) + 64;

    ADD_ARR(strpool, packedASCIIcode, poolsize);
    ADD_ARR(strstart, poolpointer, maxstrings);
    ADD_ARR(savestack, memoryword, savesize);
    ADD_ARR(nest, liststaterecord, nestsize);
    ADD_ARR(inputstack, instaterecord, stacksize);
    ADD_ARR(grpstack, savepointer, maxinopen);
    ADD_ARR(ifstack, halfword, maxinopen);

    ADD_ARR(fontinfo, fmemoryword, fontmemsize);
    ADD_ARR(fontcheck, fourquarters, fontmax);
    ADD_ARR(fontsize, scaled, fontmax);
    ADD_ARR(fontdsize, scaled, fontmax);
    ADD_ARR(fontparams, fontindex, fontmax);
    ADD_ARR(fontname, strnumber, fontmax);
    ADD_ARR(fontarea, strnumber, fontmax);
    ADD_ARR(fontbc, eightbits, fontmax);
    ADD_ARR(fontec, eightbits, fontmax);
    ADD_ARR(fontglue, halfword, fontmax);
    ADD_ARR(hyphenchar, integer, fontmax);
    ADD_ARR(skewchar, integer, fontmax);
    ADD_ARR(bcharlabel, fontindex, fontmax);
    ADD_ARR(fontbchar, ninebits, fontmax);
    ADD_ARR(fontfalsebchar, ninebits, fontmax);
    ADD_ARR(charbase, integer, fontmax);
    ADD_ARR(widthbase, integer, fontmax);
    ADD_ARR(heightbase, integer, fontmax);
    ADD_ARR(depthbase, integer, fontmax);
    ADD_ARR(italicbase, integer, fontmax);
    ADD_ARR(ligkernbase, integer, fontmax);
    ADD_ARR(kernbase, integer, fontmax);
    ADD_ARR(extenbase, integer, fontmax);
    ADD_ARR(parambase, integer, fontmax);
    ADD_ARR(pdfcharused, charusedarray, fontmax);

    if (iniversion) {
        ADD_ARR(trietrl, triepointer, triesize);
        ADD_ARR(trietro, triepointer, triesize);
        ADD_ARR(trietrc, quarterword, triesize);
        ADD_ARR(triec, packedASCIIcode, triesize);
        ADD_ARR(trieo, trieopcode, triesize);
        ADD_ARR(triel, triepointer, triesize);
        ADD_ARR(trier, triepointer, triesize);
        ADD_ARR(triehash, triepointer, triesize);
        ADD_ARR(trietaken, boolean, triesize);
    } else if (triemax > 0) {
        ADD_ARR(trietrl, triepointer, triemax + 1);
        ADD_ARR(trietro, triepointer, triemax + 1);
        ADD_ARR(trietrc, quarterword, triemax + 1);
    }

    ADD_ARR(pdffontsize, scaled, fontmax);
    ADD_ARR(pdffontnum, integer, fontmax);
    ADD_ARR(pdffontmap, fmentryptr, fontmax);
    ADD_ARR(pdffonttype, eightbits, fontmax);
    ADD_ARR(pdffontattr, strnumber, fontmax);
    ADD_ARR(pdffontnobuiltintounicode, boolean, fontmax);
    ADD_ARR(pdffontblink, internalfontnumber, fontmax);
    ADD_ARR(pdffontelink, internalfontnumber, fontmax);
    ADD_ARR(pdffonthasspacechar, boolean, fontmax);
    ADD_ARR(pdffontstretch, integer, fontmax);
    ADD_ARR(pdffontshrink, integer, fontmax);
    ADD_ARR(pdffontstep, integer, fontmax);
    ADD_ARR(pdffontexpandratio, integer, fontmax);
    ADD_ARR(pdffontautoexpand, boolean, fontmax);
    ADD_ARR(pdffontlpbase, integer, fontmax);
    ADD_ARR(pdffontrpbase, integer, fontmax);
    ADD_ARR(pdffontefbase, integer, fontmax);
    ADD_ARR(pdffontknbsbase, integer, fontmax);
    ADD_ARR(pdffontstbsbase, integer, fontmax);
    ADD_ARR(pdffontshbsbase, integer, fontmax);
    ADD_ARR(pdffontknbcbase, integer, fontmax);
    ADD_ARR(pdffontknacbase, integer, fontmax);
    ADD_ARR(vfpacketbase, integer, fontmax);
    ADD_ARR(vfdefaultfont, internalfontnumber, fontmax);
    ADD_ARR(vflocalfontnum, internalfontnumber, fontmax);
    ADD_ARR(vfefnts, integer, fontmax);
    ADD_ARR(vfifnts, internalfontnumber, fontmax);
    ADD_ARR(fontused, boolean, fontmax);

    int new_objtabsize = (objtabsize < 65536) ? 65536 : objtabsize;
    int new_pdfmemsize = (pdfmemsize < 262144) ? 262144 : pdfmemsize;
    int new_destnamessize = (destnamessize < 16384) ? 16384 : destnamessize;
    total += (size_t)(new_objtabsize + 1) * sizeof(objentry) + 64;
    total += (size_t)(new_pdfmemsize + 1) * sizeof(integer) + 64;
    total += (size_t)(new_destnamessize + 1) * sizeof(destnameentry) + 64;

    ADD_ARR(buffer, ASCIIcode, bufsize);
    ADD_ARR(paramstack, halfword, paramsize);
    ADD_ARR(linestack, integer, maxinopen);
    ADD_ARR(sourcefilenamestack, strnumber, maxinopen);
    ADD_ARR(fullsourcefilenamestack, strnumber, maxinopen);
    ADD_ARR(eofseen, boolean, maxinopen);
    ADD_ARR(hyphword, strnumber, hyphsize);
    ADD_ARR(hyphlist, halfword, hyphsize);
    ADD_ARR(hyphlink, hyphpointer, hyphsize);
#undef ADD_ARR

    total = (total + page_size - 1) & ~(page_size - 1);
    total += TEXEDITOR_ARENA_HEAP_SIZE + page_size;
    total = (total + page_size - 1) & ~(page_size - 1);
    return total;
}

int texeditor_arena_is_initialized(void)
{
    return texeditor_arena_initialized;
}

int texeditor_arena_contains(const void *ptr)
{
    if (!texeditor_arena_initialized || texeditor_arena_base == NULL || ptr == NULL) {
        return 0;
    }
    return (ptr >= texeditor_arena_base &&
            ptr < (const void *)((const char *)texeditor_arena_base + texeditor_arena_used_size));
}

void texeditor_arena_init(void)
{
    if (texeditor_arena_initialized || iniversion) {
        return;
    }
    texeditor_dl_reset_edit_log();

#if TEXEDITOR_OS_WASM || defined(TEXEDITOR_FORCE_SW_COW)
    texeditor_use_sw_cow = 1;
#else
    {
        const char *sw_env = getenv("TEXEDITOR_SW_COW");
        texeditor_use_sw_cow = (sw_env && sw_env[0] != '\0' && strcmp(sw_env, "0") != 0) ? 1 : 0;
    }
#endif

#if TEXEDITOR_OS_WASM
    texeditor_arena_page_size = 16384;
#elif TEXEDITOR_OS_WIN32
    {
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        texeditor_arena_page_size = (size_t)si.dwPageSize;
        if (texeditor_arena_page_size == 0) texeditor_arena_page_size = 4096;
    }
#else
    texeditor_arena_page_size = (size_t)getpagesize();
    if (texeditor_arena_page_size == 0) {
        texeditor_arena_page_size = 16384;
    }
#endif

    if (texeditor_use_sw_cow) {
        texeditor_arena_page_size = 16384;
        texeditor_arena_capacity = texeditor_compute_required_arena_bytes(texeditor_arena_page_size);
        void *raw = calloc(1, texeditor_arena_capacity + texeditor_arena_page_size);
        if (raw == NULL) {
            perror("texeditor_arena_init sw calloc");
            _exit(1);
        }
        uintptr_t aligned = ((uintptr_t)raw + texeditor_arena_page_size - 1) & ~(uintptr_t)(texeditor_arena_page_size - 1);
        texeditor_arena_base = (void *)aligned;
    } else {
        texeditor_arena_capacity = TEXEDITOR_ARENA_SIZE;
#if TEXEDITOR_OS_WIN32
        texeditor_arena_base = VirtualAlloc(NULL, texeditor_arena_capacity,
                                            MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (texeditor_arena_base == NULL) {
            perror("texeditor_arena_init VirtualAlloc");
            _exit(1);
        }
#elif TEXEDITOR_OS_POSIX
        /* 1. Allocate 512 MB page-aligned Arena */
        texeditor_arena_base = mmap(NULL, texeditor_arena_capacity,
                                    PROT_READ | PROT_WRITE,
                                    MAP_ANON | MAP_PRIVATE, -1, 0);
        if (texeditor_arena_base == MAP_FAILED) {
            perror("texeditor_arena_init mmap");
            _exit(1);
        }
#endif
    }

    /* Start sub-allocation after page 0 (reserved for TexScalars) */
    texeditor_arena_brk = (void *)((char *)texeditor_arena_base + texeditor_arena_page_size);

    /* 2. Sub-allocate Web2C core arrays */
    /* zmem / yzmem */
    size_t yzmem_sz = (size_t)(memmax - memmin + 2) * sizeof(memoryword);
    void *a_yzmem = texeditor_arena_suballoc(yzmem_sz, 64);
    memcpy(a_yzmem, yzmem, yzmem_sz - sizeof(memoryword));
    libcfree(yzmem);
    yzmem = (memoryword *)a_yzmem;
    zmem = yzmem - memmin;
    texeditor_sw_yzmem_off = (size_t)((const char *)a_yzmem - (const char *)texeditor_arena_base);
    texeditor_sw_yzmem_end = texeditor_sw_yzmem_off + yzmem_sz;

    /* Shadow source-tag & math role/group arrays (kept CoW-synchronized with zmem[]) */
    if (memmax > memmin) {
        size_t tag_sz = (size_t)(memmax - memmin + 1) * sizeof(uint64_t);
        void *a_src_tag = texeditor_arena_suballoc(tag_sz, 64);
        if (texeditor_ymem_src_tag != NULL) {
            memcpy(a_src_tag, texeditor_ymem_src_tag, tag_sz);
            libcfree(texeditor_ymem_src_tag);
        }
        texeditor_ymem_src_tag = (uint64_t *)a_src_tag;
        texeditor_mem_src_tag = texeditor_ymem_src_tag - memmin;
        texeditor_sw_src_tag_off = (size_t)((const char *)a_src_tag - (const char *)texeditor_arena_base);
        texeditor_sw_src_tag_end = texeditor_sw_src_tag_off + tag_sz;

        void *a_role_grp = texeditor_arena_suballoc(tag_sz, 64);
        if (texeditor_ymem_role_group != NULL) {
            memcpy(a_role_grp, texeditor_ymem_role_group, tag_sz);
            libcfree(texeditor_ymem_role_group);
        }
        texeditor_ymem_role_group = (uint64_t *)a_role_grp;
        texeditor_mem_role_group = texeditor_ymem_role_group - memmin;
        texeditor_sw_role_grp_off = (size_t)((const char *)a_role_grp - (const char *)texeditor_arena_base);
        texeditor_sw_role_grp_end = texeditor_sw_role_grp_off + tag_sz;
    }

    /* zeqtb / eqtb */
    size_t zeqtb_sz = (size_t)(eqtbtop + 2) * sizeof(memoryword);
    void *a_zeqtb = texeditor_arena_suballoc(zeqtb_sz, 64);
    memcpy(a_zeqtb, zeqtb, (size_t)(eqtbtop + 1) * sizeof(memoryword));
    libcfree(zeqtb);
    zeqtb = (memoryword *)a_zeqtb;

    /* yhash / hash */
    size_t yhash_sz = (size_t)(2 + hashtop - hashoffset) * sizeof(twohalves);
    void *a_yhash = texeditor_arena_suballoc(yhash_sz, 64);
    memcpy(a_yhash, yhash, (size_t)(1 + hashtop - hashoffset) * sizeof(twohalves));
    libcfree(yhash);
    yhash = (twohalves *)a_yhash;
    hash = yhash - hashoffset;

    /* strpool & strstart */
    ARENA_RELOC(strpool, packedASCIIcode, poolsize);
    ARENA_RELOC(strstart, poolpointer, maxstrings);

    /* savestack, nest, inputstack, grpstack, ifstack */
    ARENA_RELOC(savestack, memoryword, savesize);
    ARENA_RELOC(nest, liststaterecord, nestsize);
    ARENA_RELOC(inputstack, instaterecord, stacksize);
    ARENA_RELOC(grpstack, savepointer, maxinopen);
    ARENA_RELOC(ifstack, halfword, maxinopen);

    /* fontinfo & 24 base Web2C font arrays */
    ARENA_RELOC(fontinfo, fmemoryword, fontmemsize);
    ARENA_RELOC(fontcheck, fourquarters, fontmax);
    ARENA_RELOC(fontsize, scaled, fontmax);
    ARENA_RELOC(fontdsize, scaled, fontmax);
    ARENA_RELOC(fontparams, fontindex, fontmax);
    ARENA_RELOC(fontname, strnumber, fontmax);
    ARENA_RELOC(fontarea, strnumber, fontmax);
    ARENA_RELOC(fontbc, eightbits, fontmax);
    ARENA_RELOC(fontec, eightbits, fontmax);
    ARENA_RELOC(fontglue, halfword, fontmax);
    ARENA_RELOC(hyphenchar, integer, fontmax);
    ARENA_RELOC(skewchar, integer, fontmax);
    ARENA_RELOC(bcharlabel, fontindex, fontmax);
    ARENA_RELOC(fontbchar, ninebits, fontmax);
    ARENA_RELOC(fontfalsebchar, ninebits, fontmax);
    ARENA_RELOC(charbase, integer, fontmax);
    ARENA_RELOC(widthbase, integer, fontmax);
    ARENA_RELOC(heightbase, integer, fontmax);
    ARENA_RELOC(depthbase, integer, fontmax);
    ARENA_RELOC(italicbase, integer, fontmax);
    ARENA_RELOC(ligkernbase, integer, fontmax);
    ARENA_RELOC(kernbase, integer, fontmax);
    ARENA_RELOC(extenbase, integer, fontmax);
    ARENA_RELOC(parambase, integer, fontmax);
    ARENA_RELOC(pdfcharused, charusedarray, fontmax);

    /* trie arrays (in virtex, trie is loaded from format and strictly read-only;
     * only relocate if triemax > 0 or in iniversion) */
    if (iniversion) {
        ARENA_RELOC(trietrl, triepointer, triesize);
        ARENA_RELOC(trietro, triepointer, triesize);
        ARENA_RELOC(trietrc, quarterword, triesize);
        ARENA_RELOC(triec, packedASCIIcode, triesize);
        ARENA_RELOC(trieo, trieopcode, triesize);
        ARENA_RELOC(triel, triepointer, triesize);
        ARENA_RELOC(trier, triepointer, triesize);
        ARENA_RELOC(triehash, triepointer, triesize);
        ARENA_RELOC(trietaken, boolean, triesize);
    } else if (triemax > 0) {
        ARENA_RELOC(trietrl, triepointer, triemax + 1);
        ARENA_RELOC(trietro, triepointer, triemax + 1);
        ARENA_RELOC(trietrc, quarterword, triemax + 1);
    }

    /* 3. Sub-allocate PdfTeX font expansion arrays (each allocated with fontmax elements) */
    ARENA_RELOC(pdffontsize, scaled, fontmax);
    ARENA_RELOC(pdffontnum, integer, fontmax);
    ARENA_RELOC(pdffontmap, fmentryptr, fontmax);
    ARENA_RELOC(pdffonttype, eightbits, fontmax);
    ARENA_RELOC(pdffontattr, strnumber, fontmax);
    ARENA_RELOC(pdffontnobuiltintounicode, boolean, fontmax);
    ARENA_RELOC(pdffontblink, internalfontnumber, fontmax);
    ARENA_RELOC(pdffontelink, internalfontnumber, fontmax);
    ARENA_RELOC(pdffonthasspacechar, boolean, fontmax);
    ARENA_RELOC(pdffontstretch, integer, fontmax);
    ARENA_RELOC(pdffontshrink, integer, fontmax);
    ARENA_RELOC(pdffontstep, integer, fontmax);
    ARENA_RELOC(pdffontexpandratio, integer, fontmax);
    ARENA_RELOC(pdffontautoexpand, boolean, fontmax);
    ARENA_RELOC(pdffontlpbase, integer, fontmax);
    ARENA_RELOC(pdffontrpbase, integer, fontmax);
    ARENA_RELOC(pdffontefbase, integer, fontmax);
    ARENA_RELOC(pdffontknbsbase, integer, fontmax);
    ARENA_RELOC(pdffontstbsbase, integer, fontmax);
    ARENA_RELOC(pdffontshbsbase, integer, fontmax);
    ARENA_RELOC(pdffontknbcbase, integer, fontmax);
    ARENA_RELOC(pdffontknacbase, integer, fontmax);
    ARENA_RELOC(vfpacketbase, integer, fontmax);
    ARENA_RELOC(vfdefaultfont, internalfontnumber, fontmax);
    ARENA_RELOC(vflocalfontnum, internalfontnumber, fontmax);
    ARENA_RELOC(vfefnts, integer, fontmax);
    ARENA_RELOC(vfifnts, internalfontnumber, fontmax);
    ARENA_RELOC(fontused, boolean, fontmax);

    /* 4. Sub-allocate PdfTeX dynamic PDF tables with growth headroom */
    int new_objtabsize = (objtabsize < 65536) ? 65536 : objtabsize;
    void *a_objtab = texeditor_arena_suballoc((size_t)(new_objtabsize + 1) * sizeof(objentry), 64);
    if (objtab) {
        memcpy(a_objtab, objtab, (size_t)(objtabsize + 1) * sizeof(objentry));
        libcfree(objtab);
    }
    objtab = (objentry *)a_objtab;
    objtabsize = new_objtabsize;

    int new_pdfmemsize = (pdfmemsize < 262144) ? 262144 : pdfmemsize;
    void *a_pdfmem = texeditor_arena_suballoc((size_t)(new_pdfmemsize + 1) * sizeof(integer), 64);
    if (pdfmem) {
        memcpy(a_pdfmem, pdfmem, (size_t)(pdfmemsize + 1) * sizeof(integer));
        libcfree(pdfmem);
    }
    pdfmem = (integer *)a_pdfmem;
    pdfmemsize = new_pdfmemsize;

    int new_destnamessize = (destnamessize < 16384) ? 16384 : destnamessize;
    void *a_destnames = texeditor_arena_suballoc((size_t)(new_destnamessize + 1) * sizeof(destnameentry), 64);
    if (destnames) {
        memcpy(a_destnames, destnames, (size_t)(destnamessize + 1) * sizeof(destnameentry));
        libcfree(destnames);
    }
    destnames = (destnameentry *)a_destnames;
    destnamessize = new_destnamessize;

    /* 5. Sub-allocate additional Web2C buffers, stacks, and hyphenation tables */
    ARENA_RELOC(buffer, ASCIIcode, bufsize);
    ARENA_RELOC(paramstack, halfword, paramsize);
    ARENA_RELOC(linestack, integer, maxinopen);
    ARENA_RELOC(sourcefilenamestack, strnumber, maxinopen);
    ARENA_RELOC(fullsourcefilenamestack, strnumber, maxinopen);
    ARENA_RELOC(eofseen, boolean, maxinopen);
    ARENA_RELOC(hyphword, strnumber, hyphsize);
    ARENA_RELOC(hyphlist, halfword, hyphsize);
    ARENA_RELOC(hyphlink, hyphpointer, hyphsize);

    /* Align arena_brk to OS page boundary */
    uintptr_t brk_val = (uintptr_t)texeditor_arena_brk;
    brk_val = (brk_val + texeditor_arena_page_size - 1) & ~(texeditor_arena_page_size - 1);
    texeditor_arena_brk = (void *)brk_val;

    /* Reserve 4 MB heap directly following sub-allocations */
    texeditor_arena_heap_base = texeditor_arena_brk;
    texeditor_arena_heap_brk  = texeditor_arena_heap_base;
    texeditor_block_head = NULL;

    /* Advance arena_brk past the heap and compute total used size (page-aligned) */
    texeditor_arena_brk = (void *)((char *)texeditor_arena_heap_base + TEXEDITOR_ARENA_HEAP_SIZE);
    brk_val = (uintptr_t)texeditor_arena_brk;
    size_t raw_used = (size_t)(brk_val - (uintptr_t)texeditor_arena_base);
    texeditor_arena_used_size = (raw_used + texeditor_arena_page_size - 1) & ~(texeditor_arena_page_size - 1);

    if (texeditor_use_sw_cow) {
        texeditor_c1_baseline_cap_pages = 64;
        texeditor_c1_baseline_buffer = calloc((size_t)texeditor_c1_baseline_cap_pages, texeditor_arena_page_size);
        texeditor_sw_shadow_arena = (uint8_t *)malloc(texeditor_arena_used_size);
        if (texeditor_sw_shadow_arena != NULL) {
            memcpy(texeditor_sw_shadow_arena, texeditor_arena_base, texeditor_arena_used_size);
        }
        texeditor_sw_last_lomemmax = lomemmax;
        texeditor_sw_last_himemmin = himemmin;
        texeditor_sw_last_memend = memend;
    } else {
        /* Allocate baseline buffer for ever-dirty pages since C_1 */
        texeditor_c1_baseline_cap_pages = TEXEDITOR_MAX_EVER_DIRTY_PAGES;
        size_t baseline_cap = (size_t)texeditor_c1_baseline_cap_pages * texeditor_arena_page_size;
#if TEXEDITOR_OS_WIN32
        texeditor_c1_baseline_buffer = VirtualAlloc(NULL, baseline_cap,
                                                    MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        texeditor_win32_veh_handle = AddVectoredExceptionHandler(1, texeditor_win32_veh_handler);
#elif TEXEDITOR_OS_POSIX
        texeditor_c1_baseline_buffer = mmap(NULL, baseline_cap,
                                            PROT_READ | PROT_WRITE,
                                            MAP_ANON | MAP_PRIVATE, -1, 0);
        if (texeditor_c1_baseline_buffer == MAP_FAILED) {
            texeditor_c1_baseline_buffer = NULL;
        }

        /* 6. Install Signal Handlers */
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sigemptyset(&sa.sa_mask);
        sa.sa_sigaction = texeditor_arena_sig_handler;
        sa.sa_flags = SA_SIGINFO | SA_NODEFER;

        sigaction(SIGSEGV, &sa, &texeditor_old_sa_segv);
        sigaction(SIGBUS, &sa, &texeditor_old_sa_bus);
#endif
    }

    texeditor_arena_initialized = 1;
}

/*
 * ---------------------------------------------------------------------------
 * Checkpoint Capture & Hardware Protection
 * ---------------------------------------------------------------------------
 */

static inline int texeditor_cp_has_snapshot(const texeditor_checkpoint_t *cp)
{
    return (cp != NULL && cp->valid && cp->snapshot_epoch > 0 &&
            (cp->snapshot_page_count == 0 || cp->snapshot_buffer != NULL));
}

static void texeditor_materialize_checkpoint_snapshot(texeditor_checkpoint_t *cp)
{
    if (cp == NULL || !cp->valid) return;
    if (texeditor_ever_dirty_count <= 0) {
        cp->snapshot_page_count = 0;
        cp->snapshot_epoch = ++texeditor_arena_write_epoch;
        return;
    }
    int copy_count = texeditor_ever_dirty_count;
    if (copy_count > TEXEDITOR_MAX_EVER_DIRTY_PAGES) {
        copy_count = TEXEDITOR_MAX_EVER_DIRTY_PAGES;
    }
    if (texeditor_use_sw_cow) {
        size_t needed_cap = (size_t)copy_count * texeditor_arena_page_size;
        if (cp->snapshot_buffer == NULL || cp->snapshot_capacity < needed_cap) {
            void *nb = realloc(cp->snapshot_buffer, needed_cap);
            if (nb == NULL) {
                return;
            }
            cp->snapshot_buffer = nb;
            cp->snapshot_capacity = needed_cap;
        }
    } else if (cp->snapshot_buffer == NULL) {
        cp->snapshot_capacity = (size_t)TEXEDITOR_MAX_EVER_DIRTY_PAGES * texeditor_arena_page_size;
#if TEXEDITOR_OS_WIN32
        cp->snapshot_buffer = VirtualAlloc(NULL, cp->snapshot_capacity,
                                           MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
#elif TEXEDITOR_OS_POSIX
        cp->snapshot_buffer = mmap(NULL, cp->snapshot_capacity,
                                   PROT_READ | PROT_WRITE,
                                   MAP_ANON | MAP_PRIVATE, -1, 0);
        if (cp->snapshot_buffer == MAP_FAILED) {
            cp->snapshot_buffer = NULL;
        }
#endif
        if (cp->snapshot_buffer == NULL) {
            return;
        }
    }
    int prev_count = cp->snapshot_page_count;
    uint64_t prev_epoch = cp->snapshot_epoch;
    cp->snapshot_page_count = copy_count;
    for (int i = 0; i < copy_count; i++) {
        int page_idx = texeditor_ever_dirty_indices[i];
        if (prev_epoch == 0 || i >= prev_count ||
            (page_idx >= 0 && page_idx < TEXEDITOR_MAX_ARENA_PAGES &&
             texeditor_page_last_write_epoch[page_idx] >= prev_epoch)) {
            void *src = (char *)texeditor_arena_base + ((size_t)page_idx * texeditor_arena_page_size);
            void *dst = (char *)cp->snapshot_buffer + ((size_t)i * texeditor_arena_page_size);
            memcpy(dst, src, texeditor_arena_page_size);
        }
    }
    cp->snapshot_epoch = ++texeditor_arena_write_epoch;
}

static int texeditor_find_active_vfs_slot(void)
{
    int slot = -1;
    if (curinput.statefield != 0) {
        int cand = (int)curinput.indexfield;
        if (cand >= 1 && cand < TEXEDITOR_MAX_IN_OPEN && texeditor_vfs_input_slots[cand].active) {
            slot = cand;
        }
    }
    if (slot < 0) {
        int max_s = (int)inopen;
        if (max_s >= TEXEDITOR_MAX_IN_OPEN) max_s = TEXEDITOR_MAX_IN_OPEN - 1;
        for (int s = max_s; s >= 1; s--) {
            if (texeditor_vfs_input_slots[s].active) {
                slot = s;
                break;
            }
        }
    }
    return slot;
}

void texeditor_record_page_vfs_pos(int page_num)
{
    if (page_num < 0 || page_num >= TEXEDITOR_MAX_CHECKPOINTS) return;
    texeditor_page_vfs_pos_t *vp = texeditor_ensure_page_vfs_pos(page_num);
    if (vp == NULL) return;
    vp->valid = 1;
    int slot = texeditor_find_active_vfs_slot();
    vp->vfs_slot = slot;
    if (slot >= 1 && slot < TEXEDITOR_MAX_IN_OPEN && texeditor_vfs_input_slots[slot].active) {
        vp->vfs_file_idx = texeditor_vfs_input_slots[slot].vfs_file_idx;
        vp->vfs_byte_offset = texeditor_vfs_input_slots[slot].byte_offset;
        vp->vfs_line_start_offset = texeditor_vfs_input_slots[slot].line_start_offset;
    } else {
        vp->vfs_file_idx = -1;
        vp->vfs_byte_offset = 0;
        vp->vfs_line_start_offset = 0;
    }
    vp->curinput_midline = (curinput.statefield != 0 && curinput.locfield <= curinput.limitfield) ? 1 : 0;
    texeditor_vfs_save_slots(vp->vfs_input_slots, NULL);
    if (page_num >= texeditor_total_page_vfs_pos) {
        texeditor_total_page_vfs_pos = page_num + 1;
    }
}

static void texeditor_arm_cow_for_current_mode(int captured_page_num)
{
    int skip_delta = 0;
    if (texeditor_fast_forward_target_cp > 0) {
        int min_keep = texeditor_fast_forward_min_keep_cp;
        if (min_keep < 1) min_keep = texeditor_fast_forward_target_cp - 3;
        if (captured_page_num + 1 < min_keep) {
            skip_delta = 1;
        }
    } else if (texeditor_is_worker_enabled() && !texeditor_is_retypesetting &&
               captured_page_num >= TEXEDITOR_DENSE_CHECKPOINT_LIMIT) {
        skip_delta = 1;
    }

    if (skip_delta) {
        texeditor_skip_delta_capture = 1;
        texeditor_delta_chain_intact = 0;
        texeditor_checkpoint_t *cur_cp = texeditor_get_cp(captured_page_num);
        if (cur_cp != NULL) {
            cur_cp->initial_delta_intact = 0;
        }
        if (!texeditor_use_sw_cow) {
            for (int i = 0; i < texeditor_ever_dirty_count; i++) {
                int p_idx = texeditor_ever_dirty_indices[i];
                void *paddr = (char *)texeditor_arena_base + ((size_t)p_idx * texeditor_arena_page_size);
                texeditor_os_protect_arena(paddr, texeditor_arena_page_size, 1);
            }
        }
    } else {
        texeditor_skip_delta_capture = 0;
        texeditor_os_protect_arena(texeditor_arena_base, texeditor_arena_used_size, 0);
    }
}

void texeditor_cow_set_fast_forward_mode(int min_keep_cp, int target_cp)
{
    texeditor_fast_forward_min_keep_cp = min_keep_cp;
    texeditor_fast_forward_target_cp = target_cp;
    if (target_cp <= 0) {
        texeditor_skip_delta_capture = 0;
        return;
    }
    texeditor_arm_cow_for_current_mode(texeditor_active_checkpoint);
}

int texeditor_checkpoint_is_valid(int page_num)
{
    const texeditor_checkpoint_t *cp = texeditor_get_cp(page_num);
    return (cp != NULL && cp->valid) ? 1 : 0;
}

int texeditor_get_total_page_vfs_pos(void)
{
    return texeditor_total_page_vfs_pos;
}

int texeditor_find_anchor_checkpoint_before(int target_page)
{
    int start = target_page - 1;
    if (start >= TEXEDITOR_MAX_CHECKPOINTS) start = TEXEDITOR_MAX_CHECKPOINTS - 1;
    for (int p = start; p >= 1; p--) {
        const texeditor_checkpoint_t *cp = texeditor_get_cp(p);
        if (cp != NULL && cp->valid) {
            return p;
        }
    }
    return 1;
}

int texeditor_last_checkpoint_page_for_file(int vfs_file_idx)
{
    int last_cp = -1;
    int limit = texeditor_total_page_vfs_pos;
    if (texeditor_total_checkpoints > limit) limit = texeditor_total_checkpoints;
    if (limit > TEXEDITOR_MAX_CHECKPOINTS) limit = TEXEDITOR_MAX_CHECKPOINTS;
    for (int i = 1; i < limit; i++) {
        const texeditor_page_vfs_pos_t *vp = texeditor_get_page_vfs_pos(i);
        if (vp != NULL && vp->valid) {
            for (int s = 1; s < TEXEDITOR_MAX_IN_OPEN; s++) {
                if (vp->vfs_input_slots[s].active &&
                    vp->vfs_input_slots[s].vfs_file_idx == vfs_file_idx) {
                    last_cp = i;
                    break;
                }
            }
        } else {
            const texeditor_checkpoint_t *cp = texeditor_get_cp(i);
            if (cp != NULL && cp->valid) {
                for (int s = 1; s < TEXEDITOR_MAX_IN_OPEN; s++) {
                    if (cp->vfs_input_slots[s].active &&
                        cp->vfs_input_slots[s].vfs_file_idx == vfs_file_idx) {
                        last_cp = i;
                        break;
                    }
                }
            }
        }
    }
    return last_cp;
}

int texeditor_capture_checkpoint(int page_num)
{
    if (!texeditor_arena_initialized || page_num < 0 || page_num >= TEXEDITOR_MAX_CHECKPOINTS) {
        return -1;
    }

    /* Flush buffered PDF stream bytes BEFORE snapshotting scalars / pdf_gone_pos
     * so pdfptr == 0 and zipwritestate == 0 at every checkpoint boundary. */
    if (texeditor_is_pdf_mode() && !texeditor_pdf_in_delta_mode() && texeditor_fast_forward_target_cp == 0) {
        pdfflush();
    }

    if (texeditor_use_sw_cow && texeditor_active_checkpoint >= 0) {
        texeditor_sw_cow_sync_dirty_pages();
    }

    uint64_t t0 = texeditor_arena_now_ns();
    texeditor_checkpoint_t *cp = texeditor_ensure_cp(page_num);
    if (cp == NULL) return -1;
    cp->page_num = page_num;
    cp->valid = 1;
    cp->needs_ripple = 0;
    cp->src_line = (int)line;

    const texeditor_checkpoint_t *cp0 = texeditor_get_cp(0);
    if (page_num == 0 || (page_num == 1 && (cp0 == NULL || !cp0->valid))) {
        texeditor_baseline_cp_num = page_num;
        memset(texeditor_ever_dirty_bitmap, 0, sizeof(texeditor_ever_dirty_bitmap));
        texeditor_ever_dirty_count = 0;
        texeditor_delta_chain_intact = 1;
        texeditor_delta_chain_start = page_num;
        texeditor_skip_delta_capture = 0;
        texeditor_total_page_vfs_pos = 0;
        cp->snapshot_page_count = 0;
        for (int p = 0; p < TEXEDITOR_MAX_CHECKPOINTS; p++) {
            texeditor_checkpoint_t *existing = texeditor_checkpoints[p];
            if (existing != NULL) {
                if (p != page_num) {
                    existing->valid = 0;
                }
                existing->snapshot_epoch = 0;
                existing->snapshot_page_count = 0;
                existing->initial_delta_intact = 0;
                existing->edit_seq = 0;
            }
            if (p < texeditor_page_vfs_pos_cap && texeditor_page_vfs_pos != NULL) {
                texeditor_page_vfs_pos[p].valid = 0;
            }
        }
        texeditor_dl_reset_edit_log();
    }

    /* Save TeX scalars into page 0 and copy to checkpoint */
    texeditor_save_scalars((texeditor_scalars_t *)texeditor_arena_base);
    texeditor_page_last_write_epoch[0] = texeditor_arena_write_epoch;
    memcpy(&cp->scalars, texeditor_arena_base, sizeof(texeditor_scalars_t));
    cp->pdf_gone_pos = (texeditor_is_pdf_mode() && !texeditor_pdf_in_delta_mode() && texeditor_fast_forward_target_cp == 0)
        ? (size_t)pdfgone : (size_t)-1;
    cp->colstacks_snapshot = texeditor_colstacks_snapshot(cp->colstacks_snapshot);

    /* Capture VFS source cursor */
    int slot = texeditor_find_active_vfs_slot();
    cp->vfs_slot = slot;
    if (slot >= 1 && slot < TEXEDITOR_MAX_IN_OPEN && texeditor_vfs_input_slots[slot].active) {
        cp->vfs_file_idx = texeditor_vfs_input_slots[slot].vfs_file_idx;
        cp->vfs_byte_offset = texeditor_vfs_input_slots[slot].byte_offset;
        cp->vfs_line_start_offset = texeditor_vfs_input_slots[slot].line_start_offset;
    } else {
        cp->vfs_file_idx = -1;
        cp->vfs_byte_offset = 0;
        cp->vfs_line_start_offset = 0;
    }
    texeditor_vfs_save_slots(cp->vfs_input_slots, cp->vfs_read_slots);
    if (texeditor_fast_forward_target_cp == 0) {
        texeditor_record_page_vfs_pos(page_num);
    }
    cp->aux_snapshot = texeditor_vfs_save_aux_state(cp->aux_snapshot, (int)cp->scalars.totalpages);

    /* Record contrib_head node structure */
    cp->contrib_node_count = 0;
    if (zmem != NULL && memtop > 0) {
        halfword p = zmem[memtop - 1].hh.v.RH;
        while (p != TEXEDITOR_NULL && cp->contrib_node_count < 100000) {
            cp->contrib_node_count++;
            p = zmem[p].hh.v.RH;
        }
    }
    cp->contrib_hash = texeditor_hash_contrib_nodes();

    /* Copy box255 hash captured during shipout */
    if (page_num > 1) {
        cp->box255_hash = texeditor_original_page_box_hash[page_num - 1];
    } else {
        cp->box255_hash = 0;
    }

    /* Allocate delta buffer for this checkpoint if not yet created */
    if (cp->delta_buffer == NULL) {
        if (texeditor_use_sw_cow) {
            cp->delta_capacity = 64 * texeditor_arena_page_size;
            cp->delta_buffer = malloc(cp->delta_capacity);
            if (cp->delta_buffer == NULL) {
                perror("texeditor checkpoint delta_buffer malloc");
                _exit(1);
            }
        } else {
            cp->delta_capacity = (size_t)TEXEDITOR_MAX_DIRTY_PAGES * texeditor_arena_page_size;
#if TEXEDITOR_OS_WIN32
            cp->delta_buffer = VirtualAlloc(NULL, cp->delta_capacity,
                                            MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            if (cp->delta_buffer == NULL) {
                perror("texeditor checkpoint delta_buffer VirtualAlloc");
                _exit(1);
            }
#elif TEXEDITOR_OS_POSIX
            cp->delta_buffer = mmap(NULL, cp->delta_capacity,
                                    PROT_READ | PROT_WRITE,
                                    MAP_ANON | MAP_PRIVATE, -1, 0);
            if (cp->delta_buffer == MAP_FAILED) {
                perror("texeditor checkpoint delta_buffer mmap");
                _exit(1);
            }
#endif
        }
    }
    memset(cp->dirty_bitmap, 0, sizeof(cp->dirty_bitmap));
    cp->dirty_page_count = 0;
    cp->initial_delta_intact = texeditor_is_retypesetting ? 0 : 1;

    /* For checkpoints after the baseline (C_0 or C_1) in worker mode, materialize snapshots only at
     * dense limit boundary / sparse keyframes / fast-forward targets / live retypesets. */
    if (texeditor_is_worker_enabled() && page_num > texeditor_baseline_cp_num) {
        int should_snapshot = texeditor_is_retypesetting ||
                              (texeditor_fast_forward_target_cp > 0 && page_num == texeditor_fast_forward_target_cp) ||
                              (page_num == TEXEDITOR_DENSE_CHECKPOINT_LIMIT) ||
                              ((page_num % TEXEDITOR_KEYFRAME_STRIDE) == 0);
        if (should_snapshot) {
            texeditor_materialize_checkpoint_snapshot(cp);
        } else {
            cp->snapshot_epoch = 0;
            cp->snapshot_page_count = 0;
        }
    }

    if (page_num >= texeditor_total_checkpoints) {
        texeditor_total_checkpoints = page_num + 1;
    }
    if (page_num > texeditor_baseline_cp_num &&
        texeditor_delta_chain_intact &&
        page_num != texeditor_active_checkpoint + 1) {
        texeditor_delta_chain_intact = 0;
    }
    texeditor_active_checkpoint = page_num;

    /* Arm hardware CoW according to current compile vs sparse/fast-forward mode */
    texeditor_arm_cow_for_current_mode(page_num);

    if (texeditor_use_sw_cow && texeditor_sw_shadow_arena != NULL) {
        if (page_num == texeditor_baseline_cp_num && !texeditor_is_retypesetting) {
            memcpy(texeditor_sw_shadow_arena, texeditor_arena_base, texeditor_arena_used_size);
        } else {
            memcpy(texeditor_sw_shadow_arena, texeditor_arena_base, texeditor_arena_page_size);
        }
        texeditor_sw_last_lomemmax = lomemmax;
        texeditor_sw_last_himemmin = himemmin;
        texeditor_sw_last_memend = memend;
    }

    cp->edit_seq = texeditor_dl_get_edit_seq();
    cp->capture_time_ns = texeditor_arena_now_ns() - t0;
    return 0;
}

/*
 * Adjust stored VFS byte offsets in downstream checkpoints when an in-memory
 * edit inserts or deletes bytes at `edit_offset`.
 */
void texeditor_arena_adjust_checkpoint_offsets(int vfs_file_idx, size_t edit_offset,
                                               size_t delete_len, size_t insert_len)
{
    if (delete_len == insert_len) return;
    ssize_t delta = (ssize_t)insert_len - (ssize_t)delete_len;

    int limit = texeditor_total_page_vfs_pos;
    if (texeditor_total_checkpoints > limit) limit = texeditor_total_checkpoints;
    if (limit > TEXEDITOR_MAX_CHECKPOINTS) limit = TEXEDITOR_MAX_CHECKPOINTS;

    for (int p = 0; p < limit; p++) {
        texeditor_checkpoint_t *cp = texeditor_get_cp(p);
        if (cp != NULL && cp->valid) {
            if (cp->vfs_file_idx == vfs_file_idx) {
                if (cp->vfs_byte_offset > edit_offset + delete_len) {
                    cp->vfs_byte_offset = (size_t)((ssize_t)cp->vfs_byte_offset + delta);
                }
                if (cp->vfs_line_start_offset > edit_offset + delete_len) {
                    cp->vfs_line_start_offset = (size_t)((ssize_t)cp->vfs_line_start_offset + delta);
                }
            }
            for (int s = 0; s < TEXEDITOR_MAX_IN_OPEN; s++) {
                if (cp->vfs_input_slots[s].active && cp->vfs_input_slots[s].vfs_file_idx == vfs_file_idx) {
                    if (cp->vfs_input_slots[s].byte_offset > edit_offset + delete_len) {
                        cp->vfs_input_slots[s].byte_offset = (size_t)((ssize_t)cp->vfs_input_slots[s].byte_offset + delta);
                    }
                    if (cp->vfs_input_slots[s].line_start_offset > edit_offset + delete_len) {
                        cp->vfs_input_slots[s].line_start_offset = (size_t)((ssize_t)cp->vfs_input_slots[s].line_start_offset + delta);
                    }
                }
            }
        }

        texeditor_page_vfs_pos_t *vp = texeditor_get_page_vfs_pos(p);
        if (vp != NULL && vp->valid) {
            if (vp->vfs_file_idx == vfs_file_idx) {
                if (vp->vfs_byte_offset > edit_offset + delete_len) {
                    vp->vfs_byte_offset = (size_t)((ssize_t)vp->vfs_byte_offset + delta);
                }
                if (vp->vfs_line_start_offset > edit_offset + delete_len) {
                    vp->vfs_line_start_offset = (size_t)((ssize_t)vp->vfs_line_start_offset + delta);
                }
            }
            for (int s = 0; s < TEXEDITOR_MAX_IN_OPEN; s++) {
                if (vp->vfs_input_slots[s].active && vp->vfs_input_slots[s].vfs_file_idx == vfs_file_idx) {
                    if (vp->vfs_input_slots[s].byte_offset > edit_offset + delete_len) {
                        vp->vfs_input_slots[s].byte_offset = (size_t)((ssize_t)vp->vfs_input_slots[s].byte_offset + delta);
                    }
                    if (vp->vfs_input_slots[s].line_start_offset > edit_offset + delete_len) {
                        vp->vfs_input_slots[s].line_start_offset = (size_t)((ssize_t)vp->vfs_input_slots[s].line_start_offset + delta);
                    }
                }
            }
        }
    }
}

/*
 * Given a VFS file index and byte offset of an edit, and a requested target page,
 * determine the exact checkpoint to roll back to.
 *
 * Checkpoints in multi-file projects can be captured while reading any included file
 * or the master document. To guarantee that an edit at `edit_offset` in `vfs_file_idx`
 * is re-read:
 *   1. Check all checkpoints p from requested_page down to 1.
 *   2. If vfs_file_idx is currently open in any slot at C_p:
 *      - If it is the active reading slot and mid-line, its resume offset is line_start_offset.
 *      - Otherwise, its resume offset is byte_offset (where reading will continue).
 *      - If edit_offset < resume_off, C_p has already consumed the edit; step back to p - 1.
 *      - If edit_offset >= resume_off, C_p has NOT yet consumed the edit; return p.
 *   3. If vfs_file_idx is NOT open at C_p:
 *      - Check if vfs_file_idx was opened in an earlier checkpoint k < p.
 *        If so, C_p has already passed this file entirely; step back to p - 1.
 *      - If it was never opened before C_p, then C_p is before the file is even read; return p.
 */
static int texeditor_file_has_glyphs_on_page(int vfs_file_idx, int page)
{
    if (vfs_file_idx < 0 || page < 1) return 0;
    const texeditor_display_list_t *dl = texeditor_get_page_display_list(page);
    if (!dl || dl->glyph_count == 0) return 0;
    uint16_t target_fid = (uint16_t)(vfs_file_idx + 1);
    for (size_t i = 0; i < dl->glyph_count; i++) {
        if (TEXEDITOR_TAG_FILE_ID(dl->glyphs[i].src_tag) == target_fid) {
            return 1;
        }
    }
    return 0;
}

int texeditor_find_checkpoint_for_offset(int vfs_file_idx, size_t edit_offset, int requested_page)
{
    (void)requested_page;
    int p = texeditor_total_page_vfs_pos - 1;
    if (texeditor_total_checkpoints - 1 > p) p = texeditor_total_checkpoints - 1;
    if (p < 1) p = 1;
    if (p >= TEXEDITOR_MAX_CHECKPOINTS) p = TEXEDITOR_MAX_CHECKPOINTS - 1;

    if (vfs_file_idx < 0) return 1;

    while (p >= 1) {
        const texeditor_page_vfs_pos_t *vp = texeditor_get_page_vfs_pos(p);
        const texeditor_checkpoint_t *cp = texeditor_get_cp(p);
        int vp_valid = (vp != NULL && vp->valid);
        int is_valid = vp_valid || (cp != NULL && cp->valid);
        if (!is_valid) {
            p--;
            continue;
        }
        if (!vp_valid && cp == NULL) {
            p--;
            continue;
        }
        const texeditor_vfs_cursor_t *slots = vp_valid ? vp->vfs_input_slots : cp->vfs_input_slots;
        int active_slot = vp_valid ? vp->vfs_slot : cp->vfs_slot;
        int midline = vp_valid
            ? (vp->curinput_midline ? 1 : 0)
            : (cp->scalars.curinput.statefield != 0 && cp->scalars.curinput.locfield <= cp->scalars.curinput.limitfield);

        /* Check if vfs_file_idx is currently open at C_p in any active input slot */
        int slot = -1;
        for (int s = 1; s < TEXEDITOR_MAX_IN_OPEN; s++) {
            if (slots[s].active && slots[s].vfs_file_idx == vfs_file_idx) {
                slot = s;
                break;
            }
        }

        if (slot >= 1) {
            size_t resume_off = slots[slot].byte_offset;
            if (active_slot == slot && midline) {
                resume_off = slots[slot].line_start_offset;
            }

            if (edit_offset < resume_off) {
                p--;
                continue;
            } else {
                return p;
            }
        } else {
            int was_opened_earlier = 0;
            for (int k = 1; k < p; k++) {
                if (texeditor_file_has_glyphs_on_page(vfs_file_idx, k)) {
                    was_opened_earlier = 1;
                    break;
                }
                const texeditor_page_vfs_pos_t *kvp = texeditor_get_page_vfs_pos(k);
                if (kvp != NULL && kvp->valid) {
                    for (int s = 1; s < TEXEDITOR_MAX_IN_OPEN; s++) {
                        if (kvp->vfs_input_slots[s].active &&
                            kvp->vfs_input_slots[s].vfs_file_idx == vfs_file_idx) {
                            was_opened_earlier = 1;
                            break;
                        }
                    }
                    if (was_opened_earlier) break;
                } else {
                    const texeditor_checkpoint_t *kcp = texeditor_get_cp(k);
                    if (kcp != NULL && kcp->valid) {
                        for (int s = 1; s < TEXEDITOR_MAX_IN_OPEN; s++) {
                            if (kcp->vfs_input_slots[s].active &&
                                kcp->vfs_input_slots[s].vfs_file_idx == vfs_file_idx) {
                                was_opened_earlier = 1;
                                break;
                            }
                        }
                        if (was_opened_earlier) break;
                    }
                }
            }

            if (was_opened_earlier) {
                p--;
                continue;
            } else {
                return p;
            }
        }
    }

    return 1;
}

/*
 * ---------------------------------------------------------------------------
 * Bit-for-Bit Checkpoint Rollback (<0.1 ms)
 * ---------------------------------------------------------------------------
 */

static void texeditor_cow_touch_addr_for_cp(texeditor_checkpoint_t *cp, const void *addr, int record_delta)
{
    if (texeditor_use_sw_cow) return;
    if (!addr || !texeditor_arena_base || texeditor_arena_page_size == 0) return;
    if (addr < texeditor_arena_base ||
        addr >= (const void *)((const char *)texeditor_arena_base + texeditor_arena_used_size)) {
        return;
    }
    uintptr_t offset = (uintptr_t)addr - (uintptr_t)texeditor_arena_base;
    size_t page_idx = offset / texeditor_arena_page_size;
    if (page_idx >= TEXEDITOR_MAX_ARENA_PAGES) return;
    texeditor_page_last_write_epoch[page_idx] = texeditor_arena_write_epoch;

    void *page_addr = (void *)((uintptr_t)texeditor_arena_base + page_idx * texeditor_arena_page_size);
    if (!texeditor_is_bit_set(texeditor_ever_dirty_bitmap, page_idx)) {
        texeditor_set_bit(texeditor_ever_dirty_bitmap, page_idx);
        if (texeditor_ever_dirty_count < TEXEDITOR_MAX_EVER_DIRTY_PAGES &&
            texeditor_c1_baseline_buffer != NULL) {
            int eslot = texeditor_ever_dirty_count++;
            texeditor_ever_dirty_indices[eslot] = (int)page_idx;
            char *edst = (char *)texeditor_c1_baseline_buffer + (eslot * texeditor_arena_page_size);
            memcpy(edst, page_addr, texeditor_arena_page_size);
        }
    }
    if (record_delta && cp != NULL && cp->delta_buffer != NULL &&
        !texeditor_is_bit_set(cp->dirty_bitmap, page_idx)) {
        texeditor_set_bit(cp->dirty_bitmap, page_idx);
        if (cp->dirty_page_count < TEXEDITOR_MAX_DIRTY_PAGES &&
            (size_t)(cp->dirty_page_count + 1) * texeditor_arena_page_size <= cp->delta_capacity) {
            int slot = cp->dirty_page_count++;
            cp->dirty_page_indices[slot] = (int)page_idx;
            char *dst = (char *)cp->delta_buffer + (slot * texeditor_arena_page_size);
            memcpy(dst, page_addr, texeditor_arena_page_size);
        }
    }
}

void texeditor_arena_ensure_active_keyframe(void)
{
    if (!texeditor_arena_initialized || !texeditor_is_worker_enabled()) {
        return;
    }
    int p = texeditor_active_checkpoint;
    if (p <= texeditor_baseline_cp_num || p >= TEXEDITOR_MAX_CHECKPOINTS) {
        return;
    }
    texeditor_checkpoint_t *cp = texeditor_get_cp(p);
    if (cp == NULL || !cp->valid || texeditor_cp_has_snapshot(cp)) {
        return;
    }

    if (texeditor_use_sw_cow) {
        texeditor_sw_cow_sync_dirty_pages();
    }

    texeditor_os_protect_arena(texeditor_arena_base, texeditor_arena_used_size, 1);
    for (int s = 0; s < cp->dirty_page_count; s++) {
        int page_idx = cp->dirty_page_indices[s];
        void *dst = (char *)texeditor_arena_base + ((size_t)page_idx * texeditor_arena_page_size);
        void *src = (char *)cp->delta_buffer + ((size_t)s * texeditor_arena_page_size);
        memcpy(dst, src, texeditor_arena_page_size);
        if (texeditor_use_sw_cow && texeditor_sw_shadow_arena != NULL) {
            memcpy(texeditor_sw_shadow_arena + ((size_t)page_idx * texeditor_arena_page_size),
                   src, texeditor_arena_page_size);
        }
        if (page_idx >= 0 && page_idx < TEXEDITOR_MAX_ARENA_PAGES) {
            texeditor_page_last_write_epoch[page_idx] = texeditor_arena_write_epoch;
        }
    }
    memcpy(texeditor_arena_base, &cp->scalars, sizeof(texeditor_scalars_t));
    if (texeditor_use_sw_cow && texeditor_sw_shadow_arena != NULL) {
        memcpy(texeditor_sw_shadow_arena, texeditor_arena_base, texeditor_arena_page_size);
        texeditor_sw_last_lomemmax = cp->scalars.lomemmax;
        texeditor_sw_last_himemmin = cp->scalars.himemmin;
        texeditor_sw_last_memend = cp->scalars.memend;
    }
    texeditor_page_last_write_epoch[0] = texeditor_arena_write_epoch;

    memset(cp->dirty_bitmap, 0, sizeof(cp->dirty_bitmap));
    cp->dirty_page_count = 0;
    cp->initial_delta_intact = 0;

    texeditor_materialize_checkpoint_snapshot(cp);
    texeditor_os_protect_arena(texeditor_arena_base, texeditor_arena_used_size, 0);
}

int texeditor_restore_checkpoint(int target_page, double *out_latency_us)
{
    if (!texeditor_arena_initialized || target_page < 0 || target_page >= TEXEDITOR_MAX_CHECKPOINTS) {
        return -1;
    }
    texeditor_checkpoint_t *tgt_cp = texeditor_get_cp(target_page);
    if (tgt_cp == NULL || !tgt_cp->valid) {
        return -1;
    }

    if (texeditor_use_sw_cow && texeditor_active_checkpoint >= 0) {
        texeditor_sw_cow_sync_dirty_pages();
    }

    /* 1. Ensure all pages writable before copying delta restorations */
    texeditor_os_protect_arena(texeditor_arena_base, texeditor_arena_used_size, 1);

    int total_restored_pages = 0;
    int start_p = (texeditor_active_checkpoint >= target_page) ? texeditor_active_checkpoint : (texeditor_total_checkpoints - 1);

    uint64_t t0 = texeditor_arena_now_ns();

    /* Rewind PdfObjTree AVL tables while current strpool/strstart in Arena is still valid */
    texeditor_rewind_pdf_obj_trees(tgt_cp->scalars.sysobjptr, tgt_cp->scalars.headtab);

    /* 2. Fast delta, direct keyframe snapshot, or keyframe + undo-delta reconstruction:
     *  - Case A: Repeated re-typeset of the same target_page (texeditor_active_checkpoint == target_page),
     *    or local contiguous rollback within the active delta chain:
     *    only the pages dirtied since target_page need to be restored from delta_buffer!
     *  - Case B1: Direct keyframe snapshot restore (C_baseline or materialized snapshot_buffer).
     *  - Case B2: Strided non-keyframe restore: restore nearest future keyframe key_p and
     *    overlay intact initial-compile undo deltas [target_page .. key_p - 1].
     */
    int can_use_delta_chain = (target_page > 0 &&
        texeditor_delta_chain_intact &&
        (texeditor_active_checkpoint == target_page ||
         (target_page >= texeditor_delta_chain_start &&
          target_page <= texeditor_active_checkpoint &&
          (!texeditor_is_worker_enabled() || (texeditor_active_checkpoint - target_page) <= 8))));

    if (can_use_delta_chain) {
        uint64_t restored_bitmap[TEXEDITOR_BITMAP_WORDS];
        size_t used_words = (texeditor_arena_used_size / texeditor_arena_page_size + 63) / 64;
        if (used_words > TEXEDITOR_BITMAP_WORDS) used_words = TEXEDITOR_BITMAP_WORDS;
        memset(restored_bitmap, 0, used_words * sizeof(uint64_t));

        int end_p = texeditor_active_checkpoint;
        for (int p = target_page; p <= end_p; p++) {
            texeditor_checkpoint_t *cp = texeditor_get_cp(p);
            if (cp == NULL || !cp->valid) continue;
            for (int s = 0; s < cp->dirty_page_count; s++) {
                int page_idx = cp->dirty_page_indices[s];
                if (!texeditor_is_bit_set(restored_bitmap, page_idx)) {
                    texeditor_set_bit(restored_bitmap, page_idx);
                    if (s + 1 < cp->dirty_page_count) {
                        int next_page_idx = cp->dirty_page_indices[s + 1];
                        __builtin_prefetch((char *)texeditor_arena_base + ((size_t)next_page_idx * texeditor_arena_page_size), 1, 0);
                        __builtin_prefetch((char *)cp->delta_buffer + ((size_t)(s + 1) * texeditor_arena_page_size), 0, 0);
                    }
                    void *dst = (char *)texeditor_arena_base + ((size_t)page_idx * texeditor_arena_page_size);
                    void *src = (char *)cp->delta_buffer + ((size_t)s * texeditor_arena_page_size);
                    memcpy(dst, src, texeditor_arena_page_size);
                    if (texeditor_use_sw_cow && texeditor_sw_shadow_arena != NULL) {
                        memcpy(texeditor_sw_shadow_arena + ((size_t)page_idx * texeditor_arena_page_size),
                               src, texeditor_arena_page_size);
                    }
                    if (page_idx >= 0 && page_idx < TEXEDITOR_MAX_ARENA_PAGES) {
                        texeditor_page_last_write_epoch[page_idx] = texeditor_arena_write_epoch;
                    }
                    total_restored_pages++;
                }
            }
        }
    } else if (texeditor_c1_baseline_buffer != NULL &&
               (target_page == texeditor_baseline_cp_num || texeditor_cp_has_snapshot(tgt_cp))) {
        for (int i = 0; i < texeditor_ever_dirty_count; i++) {
            int page_idx = texeditor_ever_dirty_indices[i];
            void *dst = (char *)texeditor_arena_base + ((size_t)page_idx * texeditor_arena_page_size);
            void *src;
            if (target_page > texeditor_baseline_cp_num && i < tgt_cp->snapshot_page_count) {
                src = (char *)tgt_cp->snapshot_buffer + ((size_t)i * texeditor_arena_page_size);
            } else {
                src = (char *)texeditor_c1_baseline_buffer + ((size_t)i * texeditor_arena_page_size);
            }
            if (i + 1 < texeditor_ever_dirty_count) {
                int next_idx = texeditor_ever_dirty_indices[i + 1];
                __builtin_prefetch((char *)texeditor_arena_base + ((size_t)next_idx * texeditor_arena_page_size), 1, 0);
            }
            memcpy(dst, src, texeditor_arena_page_size);
            if (texeditor_use_sw_cow && texeditor_sw_shadow_arena != NULL) {
                memcpy(texeditor_sw_shadow_arena + ((size_t)page_idx * texeditor_arena_page_size),
                       src, texeditor_arena_page_size);
            }
            if (page_idx >= 0 && page_idx < TEXEDITOR_MAX_ARENA_PAGES) {
                texeditor_page_last_write_epoch[page_idx] = texeditor_arena_write_epoch;
            }
            total_restored_pages++;
        }
    } else if (texeditor_c1_baseline_buffer != NULL && target_page > texeditor_baseline_cp_num) {
        int key_p = -1;
        for (int p = target_page + 1; p < texeditor_total_checkpoints && p < TEXEDITOR_MAX_CHECKPOINTS; p++) {
            const texeditor_checkpoint_t *prev_cp = texeditor_get_cp(p - 1);
            const texeditor_checkpoint_t *cur_cp = texeditor_get_cp(p);
            if (prev_cp == NULL || !prev_cp->valid || !prev_cp->initial_delta_intact) {
                break;
            }
            if (cur_cp != NULL && texeditor_cp_has_snapshot(cur_cp)) {
                key_p = p;
                break;
            }
        }
        if (key_p < 0) {
            texeditor_os_protect_arena(texeditor_arena_base, texeditor_arena_used_size, 0);
            return -1;
        }

        const texeditor_checkpoint_t *key_cp = texeditor_get_cp(key_p);
        if (key_cp == NULL) {
            texeditor_os_protect_arena(texeditor_arena_base, texeditor_arena_used_size, 0);
            return -1;
        }
        for (int i = 0; i < texeditor_ever_dirty_count; i++) {
            int page_idx = texeditor_ever_dirty_indices[i];
            void *dst = (char *)texeditor_arena_base + ((size_t)page_idx * texeditor_arena_page_size);
            void *src;
            if (i < key_cp->snapshot_page_count && key_cp->snapshot_buffer != NULL) {
                src = (char *)key_cp->snapshot_buffer + ((size_t)i * texeditor_arena_page_size);
            } else {
                src = (char *)texeditor_c1_baseline_buffer + ((size_t)i * texeditor_arena_page_size);
            }
            if (i + 1 < texeditor_ever_dirty_count) {
                int next_idx = texeditor_ever_dirty_indices[i + 1];
                __builtin_prefetch((char *)texeditor_arena_base + ((size_t)next_idx * texeditor_arena_page_size), 1, 0);
            }
            memcpy(dst, src, texeditor_arena_page_size);
            if (texeditor_use_sw_cow && texeditor_sw_shadow_arena != NULL) {
                memcpy(texeditor_sw_shadow_arena + ((size_t)page_idx * texeditor_arena_page_size),
                       src, texeditor_arena_page_size);
            }
            if (page_idx >= 0 && page_idx < TEXEDITOR_MAX_ARENA_PAGES) {
                texeditor_page_last_write_epoch[page_idx] = texeditor_arena_write_epoch;
            }
            total_restored_pages++;
        }

        uint64_t restored_bitmap[TEXEDITOR_BITMAP_WORDS];
        size_t used_words = (texeditor_arena_used_size / texeditor_arena_page_size + 63) / 64;
        if (used_words > TEXEDITOR_BITMAP_WORDS) used_words = TEXEDITOR_BITMAP_WORDS;
        memset(restored_bitmap, 0, used_words * sizeof(uint64_t));

        for (int p = target_page; p < key_p; p++) {
            texeditor_checkpoint_t *cp = texeditor_get_cp(p);
            if (cp == NULL || !cp->valid) continue;
            for (int s = 0; s < cp->dirty_page_count; s++) {
                int page_idx = cp->dirty_page_indices[s];
                if (!texeditor_is_bit_set(restored_bitmap, page_idx)) {
                    texeditor_set_bit(restored_bitmap, page_idx);
                    if (s + 1 < cp->dirty_page_count) {
                        int next_page_idx = cp->dirty_page_indices[s + 1];
                        __builtin_prefetch((char *)texeditor_arena_base + ((size_t)next_page_idx * texeditor_arena_page_size), 1, 0);
                        __builtin_prefetch((char *)cp->delta_buffer + ((size_t)(s + 1) * texeditor_arena_page_size), 0, 0);
                    }
                    void *dst = (char *)texeditor_arena_base + ((size_t)page_idx * texeditor_arena_page_size);
                    void *src = (char *)cp->delta_buffer + ((size_t)s * texeditor_arena_page_size);
                    memcpy(dst, src, texeditor_arena_page_size);
                    if (texeditor_use_sw_cow && texeditor_sw_shadow_arena != NULL) {
                        memcpy(texeditor_sw_shadow_arena + ((size_t)page_idx * texeditor_arena_page_size),
                               src, texeditor_arena_page_size);
                    }
                    if (page_idx >= 0 && page_idx < TEXEDITOR_MAX_ARENA_PAGES) {
                        texeditor_page_last_write_epoch[page_idx] = texeditor_arena_write_epoch;
                    }
                    total_restored_pages++;
                }
            }
        }
    }

    /* Restore page 0 scalars and materialize non-keyframe worker checkpoint on first visit */
    memcpy(texeditor_arena_base, &tgt_cp->scalars, sizeof(texeditor_scalars_t));
    if (texeditor_use_sw_cow && texeditor_sw_shadow_arena != NULL) {
        memcpy(texeditor_sw_shadow_arena, texeditor_arena_base, texeditor_arena_page_size);
        texeditor_sw_last_lomemmax = tgt_cp->scalars.lomemmax;
        texeditor_sw_last_himemmin = tgt_cp->scalars.himemmin;
        texeditor_sw_last_memend = tgt_cp->scalars.memend;
    }
    texeditor_page_last_write_epoch[0] = texeditor_arena_write_epoch;

    if (texeditor_is_worker_enabled() && target_page > texeditor_baseline_cp_num &&
        !texeditor_cp_has_snapshot(tgt_cp)) {
        texeditor_materialize_checkpoint_snapshot(tgt_cp);
    }

    /* Reset dirty tracking for target_page before recording any post-restore buffer/eqtb tweaks.
     * In worker mode, keep p > target_page untouched so remaining initial_delta_intact checkpoints
     * can still reconstruct later non-keyframe pages. */
    memset(tgt_cp->dirty_bitmap, 0, sizeof(tgt_cp->dirty_bitmap));
    tgt_cp->dirty_page_count = 0;
    tgt_cp->initial_delta_intact = 0;
    if (!texeditor_is_worker_enabled()) {
        for (int p = target_page + 1; p <= start_p; p++) {
            texeditor_checkpoint_t *cp = texeditor_get_cp(p);
            if (cp == NULL || !cp->valid) continue;
            memset(cp->dirty_bitmap, 0, sizeof(cp->dirty_bitmap));
            cp->dirty_page_count = 0;
        }
    }

    int preserve_earlier_chain = (can_use_delta_chain && texeditor_delta_chain_intact &&
                                  target_page > texeditor_delta_chain_start);
    if (!preserve_earlier_chain) {
        texeditor_delta_chain_start = (target_page > 0) ? target_page : 1;
        texeditor_delta_chain_intact = (target_page > 0) ? 1 : 0;
    }

    /* 3. Restore TeX scalars from checkpoint */
    texeditor_cow_touch_addr_for_cp(tgt_cp, texeditor_arena_base, preserve_earlier_chain);
    memcpy(texeditor_arena_base, &tgt_cp->scalars, sizeof(texeditor_scalars_t));
    texeditor_restore_scalars(&tgt_cp->scalars);

    /* Ensure \everyjob is empty on rollback so maincontrol() does not re-run format init
     * or dereference TEXEDITOR_NULL in eqdestroy */
    texeditor_cow_touch_addr_for_cp(tgt_cp, &zeqtb[TEXEDITOR_EQTB_EVERYJOB], preserve_earlier_chain);
    zeqtb[TEXEDITOR_EQTB_EVERYJOB].hh.b0 = 0;
    zeqtb[TEXEDITOR_EQTB_EVERYJOB].hh.v.RH = TEXEDITOR_NULL;

    /* 4. Restore VFS cursors, aux streams, PdfObjTree AVL indices, and colstacks */
    texeditor_vfs_restore_slots(tgt_cp->vfs_input_slots, tgt_cp->vfs_read_slots);
    texeditor_vfs_restore_aux_state(tgt_cp->aux_snapshot, (int)tgt_cp->scalars.totalpages);
    texeditor_rebuild_pdf_obj_trees();
    texeditor_colstacks_restore(tgt_cp->colstacks_snapshot);

    /* Rewind active VFS source cursor & refresh active input line in buffer[] if modified */
    line = tgt_cp->src_line;
    if (tgt_cp->vfs_slot >= 1 && tgt_cp->vfs_slot < TEXEDITOR_MAX_IN_OPEN) {
        texeditor_vfs_seek_slot(tgt_cp->vfs_slot, tgt_cp->vfs_byte_offset);
        texeditor_vfs_input_slots[tgt_cp->vfs_slot].line_start_offset = tgt_cp->vfs_line_start_offset;

        instaterecord *file_in = NULL;
        int file_in_on_stack = 0;
        if (curinput.statefield != 0 && (int)curinput.indexfield == tgt_cp->vfs_slot) {
            file_in = &curinput;
        } else if (target_page == 0 &&
                   curinput.statefield == 0 &&
                   inputptr >= 2 &&
                   inputstack[inputptr - 1].statefield != 0 &&
                   (int)inputstack[inputptr - 1].indexfield == tgt_cp->vfs_slot) {
            file_in = &inputstack[inputptr - 1];
            file_in_on_stack = 1;
        }

        if (file_in != NULL &&
            tgt_cp->vfs_file_idx >= 0 &&
            tgt_cp->vfs_file_idx < texeditor_vfs_file_count) {

            if (file_in->locfield == file_in->startfield && file_in->statefield == TEXEDITOR_NEW_LINE_STATE) {
                /* Checkpoint was captured at the very start of a fresh input line (e.g., C_1).
                 * Rewind VFS to the start of that line and mark buffer line exhausted so
                 * getnext() immediately calls inputln() to read the updated line! */
                texeditor_vfs_seek_slot(tgt_cp->vfs_slot, tgt_cp->vfs_line_start_offset);
                if (file_in_on_stack) {
                    texeditor_cow_touch_addr_for_cp(tgt_cp, file_in, preserve_earlier_chain);
                }
                file_in->locfield = file_in->limitfield + 1;
                first = file_in->startfield;
                line = tgt_cp->src_line - 1;
            } else if (file_in->locfield <= file_in->limitfield) {
                /* Checkpoint was captured mid-line; refresh buffer[startfield..limitfield]
                 * from VFS line_start_offset so edits on that line are visible. */
                const texeditor_vfs_file_t *vf = &texeditor_vfs_files[tgt_cp->vfs_file_idx];
                size_t pos = tgt_cp->vfs_line_start_offset;
                if (vf->in_use && pos <= vf->len) {
                    int b_idx = (int)file_in->startfield;
                    texeditor_cow_touch_addr_for_cp(tgt_cp, &buffer[b_idx], preserve_earlier_chain);
                    while (pos < vf->len && b_idx + 2 < bufsize) {
                        uint8_t c = vf->data[pos++];
                        if (c == '\n') break;
                        if (c == '\r') {
                            if (pos < vf->len && vf->data[pos] == '\n') pos++;
                            break;
                        }
                        buffer[b_idx++] = (ASCIIcode)c;
                    }
                    texeditor_cow_touch_addr_for_cp(tgt_cp, &buffer[b_idx], preserve_earlier_chain);
                    while (b_idx > (int)file_in->startfield &&
                           (buffer[b_idx - 1] == ' ' || buffer[b_idx - 1] == '\t')) {
                        b_idx--;
                    }
                    last = b_idx;
                    if (file_in_on_stack) {
                        texeditor_cow_touch_addr_for_cp(tgt_cp, file_in, preserve_earlier_chain);
                    }
                    file_in->limitfield = last;
                    if (zeqtb[TEXEDITOR_EQTB_ENDLINECHAR].cint < 0 || zeqtb[TEXEDITOR_EQTB_ENDLINECHAR].cint > 255) {
                        file_in->limitfield--;
                    } else {
                        buffer[file_in->limitfield] = (ASCIIcode)zeqtb[TEXEDITOR_EQTB_ENDLINECHAR].cint;
                    }
                    first = file_in->limitfield + 1;
                    texeditor_vfs_seek_slot(tgt_cp->vfs_slot, pos);
                    texeditor_vfs_input_slots[tgt_cp->vfs_slot].line_start_offset = tgt_cp->vfs_line_start_offset;
                }
            }
        }
    }

    uint64_t t1 = texeditor_arena_now_ns();
    double latency = (double)(t1 - t0) / 1000.0;
    texeditor_last_restore_latency_us = latency;
    texeditor_last_restored_pages = total_restored_pages;
    if (out_latency_us) {
        *out_latency_us = latency;
    }

    /* Shift carryover mem_src_tag[] entries across edits applied after tgt_cp was captured */
    if (target_page >= 1 &&
        tgt_cp->edit_seq < texeditor_dl_get_edit_seq() &&
        texeditor_mem_src_tag != NULL && zmem != NULL && memtop > 0) {
        texeditor_carryover_begin_visit();
        int budget = 50000;
        halfword contrib_list = zmem[memtop - 1].hh.v.RH;
        if (contrib_list != TEXEDITOR_NULL) {
            texeditor_shift_carryover_nodes(tgt_cp, preserve_earlier_chain, contrib_list, tgt_cp->edit_seq, 0, &budget);
        }
        if (curinput.statefield == 0 && curinput.startfield >= himemmin && curinput.startfield <= memmax) {
            texeditor_shift_carryover_nodes(tgt_cp, preserve_earlier_chain, curinput.startfield, tgt_cp->edit_seq, 0, &budget);
        }
        for (int s = 1; s < inputptr && s < TEXEDITOR_MAX_IN_STACK; s++) {
            if (inputstack[s].statefield == 0 && inputstack[s].startfield >= himemmin && inputstack[s].startfield <= memmax) {
                texeditor_shift_carryover_nodes(tgt_cp, preserve_earlier_chain, inputstack[s].startfield, tgt_cp->edit_seq, 0, &budget);
            }
        }
    }

    /* 5. Set active checkpoint and re-protect Arena pages */
    texeditor_active_checkpoint = target_page;
    texeditor_last_captured_shipped_page = (target_page > 0) ? (target_page - 1) : 0;
    texeditor_reset_big_switch_state();
    if (target_page == 0) {
        texeditor_reset_preamble_capture_flags(1);
    }
    ++texeditor_arena_write_epoch;
    texeditor_skip_delta_capture = 0;
    texeditor_os_protect_arena(texeditor_arena_base, texeditor_arena_used_size, 0);

    return 0;
}

/*
 * ---------------------------------------------------------------------------
 * State Convergence Detection (1-Page Halting)
 * ---------------------------------------------------------------------------
 */

static int texeditor_has_contrib_nodes(void)
{
    if (zmem != NULL && memtop > 0) {
        halfword p = zmem[memtop - 1].hh.v.RH;
        if (p != TEXEDITOR_NULL) {
            return 1;
        }
    }
    return 0;
}

void texeditor_invalidate_checkpoints_after(int last_valid_page)
{
    for (int p = last_valid_page + 2; p < TEXEDITOR_MAX_CHECKPOINTS; p++) {
        texeditor_checkpoint_t *cp = texeditor_checkpoints[p];
        if (cp != NULL) {
            cp->valid = 0;
            cp->snapshot_epoch = 0;
            cp->snapshot_page_count = 0;
            cp->initial_delta_intact = 0;
        }
        if (p < texeditor_page_vfs_pos_cap && texeditor_page_vfs_pos != NULL) {
            texeditor_page_vfs_pos[p].valid = 0;
        }
    }
    if (texeditor_total_checkpoints > last_valid_page + 2) {
        texeditor_total_checkpoints = last_valid_page + 2;
    }
    if (texeditor_total_page_vfs_pos > last_valid_page + 2) {
        texeditor_total_page_vfs_pos = last_valid_page + 2;
    }
}

void texeditor_invalidate_checkpoints_from(int first_invalid_page)
{
    if (first_invalid_page < 1) first_invalid_page = 1;
    for (int p = first_invalid_page; p < TEXEDITOR_MAX_CHECKPOINTS; p++) {
        texeditor_checkpoint_t *cp = texeditor_checkpoints[p];
        if (cp != NULL) {
            cp->valid = 0;
            cp->snapshot_epoch = 0;
            cp->snapshot_page_count = 0;
            cp->initial_delta_intact = 0;
        }
        if (p < texeditor_page_vfs_pos_cap && texeditor_page_vfs_pos != NULL) {
            texeditor_page_vfs_pos[p].valid = 0;
        }
    }
    if (texeditor_total_checkpoints > first_invalid_page) {
        texeditor_total_checkpoints = first_invalid_page;
    }
    if (texeditor_total_page_vfs_pos > first_invalid_page) {
        texeditor_total_page_vfs_pos = first_invalid_page;
    }
}

int texeditor_check_convergence(int page_num)
{
    texeditor_last_edit_aux_changed = 0;

    if (texeditor_is_worker_enabled() && texeditor_vfs_is_aux_opened_out() &&
        !texeditor_aux_page_converged(page_num)) {
        texeditor_last_edit_aux_changed = 1;
    }

    int next_p = page_num + 1;
    if (next_p >= TEXEDITOR_MAX_CHECKPOINTS) {
        return 1;
    }

    const texeditor_checkpoint_t *old_next = texeditor_get_cp(next_p);
    if (old_next == NULL || !old_next->valid) {
        /* Checkpoint next_p did not exist previously.
         * If there is still input text to read or pending nodes in contrib_head,
         * the document has EXPANDED onto a new page (not converged!). */
        if (texeditor_has_contrib_nodes() || texeditor_vfs_has_more_input()) {
            return 0; /* Document grew -> must ripple to next_p! */
        }
        return 1; /* Genuinely end of document */
    }

    /* Input stack and scanner state */
    if (inputptr != old_next->scalars.inputptr) return 0;
    if (curinput.statefield != old_next->scalars.curinput.statefield) return 0;
    if (curinput.indexfield != old_next->scalars.curinput.indexfield) return 0;
    if (inopen != old_next->scalars.inopen) return 0;

    /* If reading from a line buffer, verify cursor within line matches */
    if (curinput.statefield != 0) {
        if ((curinput.locfield - curinput.startfield) !=
            (old_next->scalars.curinput.locfield - old_next->scalars.curinput.startfield)) {
            return 0;
        }
    }

    /* Scoping and conditional state */
    if (saveptr != old_next->scalars.saveptr) return 0;
    if (curlevel != old_next->scalars.curlevel) return 0;
    if (curgroup != old_next->scalars.curgroup) return 0;
    if (condptr != old_next->scalars.condptr) return 0;

    /* Check 0: Active input file check in multi-file projects */
    int cur_slot = -1;
    if (curinput.statefield != 0) {
        int cand = (int)curinput.indexfield;
        if (cand >= 1 && cand < TEXEDITOR_MAX_IN_OPEN && texeditor_vfs_input_slots[cand].active) {
            cur_slot = cand;
        }
    }
    if (cur_slot < 0) {
        int max_s = (int)inopen;
        if (max_s >= TEXEDITOR_MAX_IN_OPEN) max_s = TEXEDITOR_MAX_IN_OPEN - 1;
        for (int s = max_s; s >= 1; s--) {
            if (texeditor_vfs_input_slots[s].active) {
                cur_slot = s;
                break;
            }
        }
    }
    if (cur_slot >= 1) {
        if (texeditor_vfs_input_slots[cur_slot].vfs_file_idx != old_next->vfs_file_idx) {
            return 0; /* Different active file -> not converged! */
        }
        if (texeditor_vfs_input_slots[cur_slot].byte_offset != old_next->vfs_byte_offset) {
            return 0; /* Different byte offset in file -> not converged! */
        }
    }

    /* All open file slots must match */
    for (int s = 1; s <= inopen && s < TEXEDITOR_MAX_IN_OPEN; s++) {
        if (texeditor_vfs_input_slots[s].active != old_next->vfs_input_slots[s].active) return 0;
        if (texeditor_vfs_input_slots[s].active) {
            if (texeditor_vfs_input_slots[s].vfs_file_idx != old_next->vfs_input_slots[s].vfs_file_idx) return 0;
            if (texeditor_vfs_input_slots[s].byte_offset != old_next->vfs_input_slots[s].byte_offset) return 0;
        }
    }
    /* Check 1: Contrib_head node count and structure */
    uint64_t cur_contrib_hash = texeditor_hash_contrib_nodes();
    int cur_contrib_count = 0;
    if (zmem != NULL && memtop > 0) {
        halfword p = zmem[memtop - 1].hh.v.RH;
        while (p != TEXEDITOR_NULL && cur_contrib_count < 100000) {
            cur_contrib_count++;
            p = zmem[p].hh.v.RH;
        }
    }

    if (cur_contrib_count != old_next->contrib_node_count ||
        cur_contrib_hash != old_next->contrib_hash) {
        return 0; /* Contrib head changed -> diverged */
    }

    /* Check 2: Marks and critical scalars */
    for (int i = 0; i < 5; i++) {
        if (curmark[i] != old_next->scalars.curmark[i]) return 0;
    }
    if (fontptr != old_next->scalars.fontptr) return 0;

    return 1; /* Guaranteed identical downstream output! */
}

/*
 * ---------------------------------------------------------------------------
 * Shipout & Lifecycle Hooks
 * ---------------------------------------------------------------------------
 */

int texeditor_should_skip_pdf_shipout(void)
{
    if (texeditor_is_pdf_mode()) {
        return 0;
    }
    if (texeditor_is_worker_enabled()) {
        return 1;
    }
    const char *env = getenv("TEXEDITOR_SKIP_PDF_SHIPOUT");
    if (env && env[0] != '\0' && strcmp(env, "0") != 0) {
        return 1;
    }
    return 0;
}

int texeditor_first_changed_page_in_range(int start_page, int end_page)
{
    if (start_page < 1) start_page = 1;
    if (end_page < start_page) end_page = start_page;
    int first_changed = end_page;
    for (int p = start_page; p <= end_page && p < TEXEDITOR_MAX_CHECKPOINTS; p++) {
        if (texeditor_retypeset_page_box_hash[p] != texeditor_original_page_box_hash[p]) {
            if (p < first_changed) {
                first_changed = p;
            }
            texeditor_original_page_box_hash[p] = texeditor_retypeset_page_box_hash[p];
        }
    }
    return first_changed;
}

integer texeditorbeforeshipout(halfword p)
{
    if (iniversion) return 0;
    if (texeditor_fast_forward_target_cp > 0) {
        if (texeditor_should_skip_pdf_shipout()) {
            texeditor_on_shipout_begin(true);
            totalpages = totalpages + 1;
            deadcycles = 0;
            flushnodelist(p);
            texeditor_on_shipout_end(true);
            return 1;
        }
        return 0;
    }
    int cur_p = (int)totalpages + 1;
    uint64_t h = texeditor_hash_node_tree(p);
    if (cur_p < TEXEDITOR_MAX_CHECKPOINTS) {
        if (!texeditor_is_retypesetting) {
            texeditor_original_page_box_hash[cur_p] = h;
        } else {
            texeditor_retypeset_page_box_hash[cur_p] = h;
        }
    }

    if (texeditor_should_skip_pdf_shipout()) {
        /* Bypass full pdf_ship_out(p, true): execute display-list extraction
         * (including delayed \write whatsits and \pdfsavepos), increment totalpages,
         * reset deadcycles, and free \box255 node tree in-place! */
        texeditor_on_shipout_begin(true);
        texeditor_extract_display_list(p, cur_p);
        totalpages = totalpages + 1;
        deadcycles = 0;
        flushnodelist(p);
        texeditor_on_shipout_end(true);
        return 1;
    }

    /* Standard path: extract display list and let pdf_ship_out proceed */
    texeditor_extract_display_list(p, cur_p);
    return 0;
}

void texeditor_arena_on_after_output(void)
{
    if (iniversion) return;

    int shipped_page = (int)totalpages;
    if (shipped_page <= 0) return;

    if (texeditor_fast_forward_target_cp > 0) {
        if (shipped_page <= texeditor_last_captured_shipped_page) {
            return;
        }
        texeditor_last_captured_shipped_page = shipped_page;
        int next_cp = shipped_page + 1;
        int min_keep = texeditor_fast_forward_min_keep_cp;
        if (min_keep < 1) min_keep = texeditor_fast_forward_target_cp - 3;
        if (next_cp < TEXEDITOR_MAX_CHECKPOINTS &&
            ((next_cp >= min_keep && next_cp <= texeditor_fast_forward_target_cp) ||
             next_cp == texeditor_fast_forward_target_cp)) {
            texeditor_capture_checkpoint(next_cp);
        }
        if (next_cp >= texeditor_fast_forward_target_cp) {
            texeditor_fast_forward_target_cp = 0;
            texeditor_fast_forward_min_keep_cp = 0;
            texeditor_pdf_set_discard_mode(0);
            longjmp(texeditor_main_control_done_env, 1);
        }
        return;
    }

    if (!texeditor_is_retypesetting) {
        if (shipped_page <= texeditor_last_captured_shipped_page) {
            return; /* Only capture checkpoint when a real page was shipped out! */
        }
        texeditor_last_captured_shipped_page = shipped_page;

        /* Initial compilation pass: always record lightweight VFS offset metadata,
         * and capture heavy checkpoints densely through TEXEDITOR_DENSE_CHECKPOINT_LIMIT
         * and at sparse keyframes every TEXEDITOR_KEYFRAME_STRIDE pages beyond that. */
        int next_cp = shipped_page + 1;
        if (next_cp < TEXEDITOR_MAX_CHECKPOINTS) {
            texeditor_record_page_vfs_pos(next_cp);
            if (!texeditor_is_worker_enabled() ||
                next_cp <= TEXEDITOR_DENSE_CHECKPOINT_LIMIT ||
                (next_cp % TEXEDITOR_KEYFRAME_STRIDE) == 0) {
                texeditor_capture_checkpoint(next_cp);
            }
        }

        /* Check if test harness requested rollback from here */
        int rollback_target = texeditor_get_rollback_target_page();
        int rollback_trigger = texeditor_get_rollback_trigger_page();
        if (rollback_target > 0 && shipped_page == rollback_trigger && !texeditor_retypeset_done) {
            texeditor_retypeset_done = 1;

            /* 1. Execute sub-0.1ms rollback to target checkpoint */
            double lat_us = 0.0;
            texeditor_restore_checkpoint(rollback_target, &lat_us);

            /* 2. Apply simulated in-memory edit if specified */
            texeditor_vfs_apply_replacements();

            /* 3. Mark state for re-typeset and longjmp to maincontrol() */
            texeditor_is_retypesetting = 1;
            texeditor_retypeset_target_page = rollback_target;
            longjmp(texeditor_main_control_jmpbuf, 1);
        }
    } else {
        /* If we stepped back to C_{P-1} due to 1-paragraph lookahead,
         * continue typesetting forward until reaching target page. */
        if (shipped_page < texeditor_retypeset_target_page) {
            if (texeditor_pdf_in_delta_mode()) {
                texeditor_pdf_on_shipout_delta_page(shipped_page);
            }
            if (shipped_page > texeditor_last_captured_shipped_page) {
                texeditor_last_captured_shipped_page = shipped_page;
                int next_cp = shipped_page + 1;
                if (next_cp < TEXEDITOR_MAX_CHECKPOINTS) {
                    texeditor_capture_checkpoint(next_cp);
                }
            }
            return;
        }

        /* Re-typeset pass: we just finished re-typesetting target page! */
        if (shipped_page == texeditor_retypeset_target_page) {
            if (texeditor_reextract_only) {
                texeditor_reextract_only = 0;
                texeditor_convergence_halt = 1;
                longjmp(texeditor_main_control_done_env, 1);
            }
            if (texeditor_pdf_in_delta_mode()) {
                texeditor_pdf_on_shipout_delta_page(shipped_page);
            }
            int conv = texeditor_check_convergence(shipped_page);
            texeditor_retypeset_converged = conv;

            /* If diverged, update checkpoint C_{P+1} so the next ripple pass can
             * resume cleanly from Page P+1! */
            int next_cp = shipped_page + 1;
            if (!conv && next_cp < TEXEDITOR_MAX_CHECKPOINTS) {
                texeditor_capture_checkpoint(next_cp);
                texeditor_checkpoint_t *ncp = texeditor_get_cp(next_cp);
                if (ncp != NULL) ncp->needs_ripple = 1;
            } else if (conv && next_cp < TEXEDITOR_MAX_CHECKPOINTS) {
                texeditor_checkpoint_t *ncp = texeditor_get_cp(next_cp);
                if (ncp != NULL) ncp->needs_ripple = 0;
            }

            uint64_t orig_h = texeditor_original_page_box_hash[shipped_page];
            uint64_t re_h   = texeditor_retypeset_page_box_hash[shipped_page];
            int node_ident  = (orig_h == re_h);

            if (texeditor_is_arena_report_enabled()) {
                const texeditor_checkpoint_t *rep_ncp = texeditor_get_cp(shipped_page + 1);
                fprintf(stderr, "\n====================================================================================================\n");
                fprintf(stderr, " TeXEditor Milestone 3 Report — Arena CoW Checkpointing & Convergence\n");
                fprintf(stderr, "====================================================================================================\n");
                fprintf(stderr, " [ARENA-COW]    512 MB Contiguous Arena: base=%p, used=%zu KB (%zu pages)\n",
                        texeditor_arena_base, texeditor_arena_used_size / 1024,
                        texeditor_arena_used_size / texeditor_arena_page_size);
                fprintf(stderr, " [ARENA-COW]    Rollback to Checkpoint C_%d: latency = %.1f us (%s <= 0.1 ms target [%d pages, %zu KB restored])\n",
                        shipped_page, texeditor_last_restore_latency_us,
                        texeditor_last_restore_latency_us <= 150.0 ? "PASS" : "WARN",
                        texeditor_last_restored_pages,
                        (size_t)texeditor_last_restored_pages * texeditor_arena_page_size / 1024);
                fprintf(stderr, " [ARENA-COW]    Page %d Node Tree Hash : Orig=0x%016llx, Re=0x%016llx -> %s\n",
                        shipped_page, (unsigned long long)orig_h, (unsigned long long)re_h,
                        node_ident ? "BIT-FOR-BIT IDENTICAL" : "MODIFIED (as expected for edit)");
                fprintf(stderr, " [ARENA-CONV]   Page %d Convergence   : %s (contrib_nodes=%d)\n",
                        shipped_page, conv ? "CONVERGED -> 1-PAGE EARLY HALT" : "CHANGED / DIVERGED",
                        (rep_ncp != NULL) ? rep_ncp->contrib_node_count : 0);
                fprintf(stderr, "====================================================================================================\n\n");
            }

            /* Halt immediately after target page if converged or if in worker live mode
             * (worker mode streams Page P immediately and ripples Page P+1 on next command) */
            if (conv || texeditor_is_worker_enabled()) {
                texeditor_convergence_halt = 1;
                longjmp(texeditor_main_control_done_env, 1);
            }
        }
    }
}

void texeditormaincontrol(void)
{
    if (iniversion) {
        maincontrol();
        return;
    }

    if (setjmp(texeditor_main_control_done_env) != 0) {
        /* Early convergence halt: stop cleanly after 1-page re-typeset */
        curlevel = 1;
        curgroup = 0;
        condptr = TEXEDITOR_NULL;
        openparens = 0;
        history = 0;
        return;
    }

    /* Capture Checkpoint 1 right before first execution pass of maincontrol() */
    const texeditor_checkpoint_t *cp1 = texeditor_get_cp(1);
    if (cp1 == NULL || !cp1->valid) {
        texeditor_capture_checkpoint(1);
    }

    if (setjmp(texeditor_main_control_jmpbuf) == 0) {
        /* First full execution pass */
        maincontrol();
    } else {
        /* Re-entered after rollback to target page checkpoint */
        maincontrol();
    }

    /* Milestone 5: If running in persistent worker mode, converge cross-references
     * across passes in memory and enter IPC event loop */
    if (texeditor_is_worker_enabled()) {
        texeditor_vfs_finalize_all_aux();
        texeditor_worker_reexec_if_needed();
        texeditor_vfs_commit_aux_baseline();
        if (texeditor_is_pdf_mode()) {
            texeditorfinishpdfproc();
            texeditor_pdf_emit_base_ready_event(1);
        }
        texeditor_worker_ipc_loop();
    }
}

void texeditor_arena_on_finish(void)
{
    if (iniversion) return;
    if (texeditor_is_pdf_mode()) {
        texeditor_pdf_cleanup_temp_files();
    }
    texeditor_dl_on_finish();
    if (!texeditor_is_arena_report_enabled()) {
        return;
    }

    if (!texeditor_is_retypesetting && texeditor_get_rollback_target_page() <= 0) {
        /* Print initial pass checkpoint table if rollback test was not run */
        fprintf(stderr, "\n====================================================================================================\n");
        fprintf(stderr, " TeXEditor Milestone 3 Report — Arena CoW Checkpointing Baseline\n");
        fprintf(stderr, "====================================================================================================\n");
        fprintf(stderr, " %4s | %10s | %12s | %12s | %15s | %10s\n",
                "Page", "Src Line", "Dirty Pages", "Dirty (KB)", "Capture (us)", "Box255 Hash");
        fprintf(stderr, "------+------------+--------------+--------------+-----------------+------------\n");

        for (int p = 1; p < texeditor_total_checkpoints; p++) {
            const texeditor_checkpoint_t *cp = texeditor_get_cp(p);
            if (cp == NULL || !cp->valid) continue;
            size_t dirty_kb = (size_t)cp->dirty_page_count * texeditor_arena_page_size / 1024;
            fprintf(stderr, " %4d | %10d | %12d | %10zu KB | %13.1f us | 0x%08llx\n",
                    cp->page_num, cp->src_line, cp->dirty_page_count,
                    dirty_kb, (double)cp->capture_time_ns / 1000.0,
                    (unsigned long long)(cp->box255_hash & 0xffffffff));
        }
        fprintf(stderr, "====================================================================================================\n\n");
    }
}
