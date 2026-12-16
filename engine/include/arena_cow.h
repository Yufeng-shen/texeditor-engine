/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 Yufeng Shen */
/*
 * arena_cow.h — Contiguous Memory Arena, Hardware-Assisted Copy-on-Write (CoW)
 * Checkpointing, and State Convergence Engine for TeXEditor Incremental PdfTeX.
 *
 * Provides:
 *  - 512 MB page-aligned mmap Arena sub-allocating Web2C & PdfTeX arrays
 *  - Hardware-assisted dirty-page tracking via mprotect(PROT_READ) + SIGBUS/SIGSEGV
 *  - Sub-millisecond bit-for-bit page rollback (memcpy of dirty pages)
 *  - 1-page state convergence check comparing contrib_head and eqtb/aux state
 *  - In-Arena 4 MB dynamic heap (arena_malloc/free) for pdftexdir C code
 */

#ifndef TEXEDITOR_ARENA_COW_H
#define TEXEDITOR_ARENA_COW_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "vfs_aux.h"

#define TEXEDITOR_ARENA_SIZE           (512 * 1024 * 1024)  /* 512 MB Arena */
#define TEXEDITOR_ARENA_HEAP_SIZE      (4 * 1024 * 1024)   /* 4 MB C heap */
#define TEXEDITOR_MAX_CHECKPOINTS      10240
#define TEXEDITOR_MAX_ARENA_PAGES      131072
#define TEXEDITOR_BITMAP_WORDS         (TEXEDITOR_MAX_ARENA_PAGES / 64)
#define TEXEDITOR_MAX_DIRTY_PAGES      4096
#define TEXEDITOR_MAX_EVER_DIRTY_PAGES   16384
#define TEXEDITOR_DENSE_CHECKPOINT_LIMIT 32
#define TEXEDITOR_KEYFRAME_STRIDE        32

typedef struct {
    int valid;
    int vfs_slot;
    int vfs_file_idx;
    size_t vfs_byte_offset;
    size_t vfs_line_start_offset;
    uint8_t curinput_midline;
    texeditor_vfs_cursor_t vfs_input_slots[TEXEDITOR_MAX_IN_OPEN];
} texeditor_page_vfs_pos_t;

/* Complete snapshot of TeX scalar state across checkpoints */
typedef struct {
    /* Dynamic memory bounds */
    halfword lomemmax;
    halfword himemmin;
    halfword memend;
    halfword avail;
    halfword rover;
    integer varused;
    integer dynused;

    /* Input buffer indices */
    integer first;
    integer last;
    integer maxbufstack;

    /* Hash & string pool */
    halfword hashused;
    halfword hashhigh;
    integer cscount;
    strnumber strptr;
    poolpointer poolptr;

    /* Scoping & Stacks */
    integer saveptr;
    quarterword curlevel;
    groupcode curgroup;
    integer curboundary;
    integer maxsavestack;

    integer nestptr;
    integer maxneststack;
    liststaterecord curlist;

    /* Token & Scanner state */
    eightbits curcmd;
    halfword curchr;
    halfword curcs;
    halfword curtok;
    unsigned char scannerstatus;
    halfword warningindex;
    halfword defref;
    integer paramptr;
    integer maxparamstack;
    integer alignstate;
    integer baseptr;
    halfword parloc;
    halfword partoken;
    boolean forceeof;
    boolean isincsname;
    boolean quotedfilename;
    boolean nameinprogress;
    unsigned char longstate;
    integer curval;
    unsigned char curvallevel;
    smallnumber radix;
    glueord curorder;
    strnumber curname;
    strnumber curarea;
    strnumber curext;
    poolpointer areadelimiter;
    poolpointer extdelimiter;
    unsigned char readopen[17];
    boolean writeopen[18];
    alphafile writefile[16];

    /* Conditionals */
    halfword condptr;
    unsigned char iflimit;
    smallnumber curif;
    integer ifline;
    integer skipline;

    integer inputptr;
    integer maxinstack;
    instaterecord curinput;
    integer inopen;
    integer openparens;

    /* Hyphenation state */
    integer hyphcount;
    integer hyphnext;

    /* Page builder & Line breaker */
    halfword pagetail;
    integer pagestail;
    unsigned char pagecontents;
    scaled pagemaxdepth;
    halfword bestpagebreak;
    integer leastpagecost;
    scaled bestsize;
    scaled bestheightplusdepth;
    scaled pagesofar[8];
    halfword lastglue;
    integer lastpenalty;
    scaled lastkern;
    integer lastnodetype;
    integer insertpenalties;
    boolean outputactive;
    boolean outputcanend;
    integer deadcycles;
    integer packbeginline;
    integer lastbadness;
    halfword adjusttail;
    halfword preadjusttail;
    halfword curalign;
    halfword curspan;
    halfword curloop;
    halfword alignptr;
    halfword curhead;
    halfword curtail;
    halfword curprehead;
    halfword curpretail;
    halfword justbox;
    halfword curbox;
    halfword aftertoken;
    halfword altrule;
    halfword lastlinefill;
    boolean dolastlinefit;
    halfword curptr;
    scaled curpagewidth;
    scaled curpageheight;
    scaled curhoffset;
    scaled curvoffset;
    integer fontexpandratio;
    halfword lastleftmostchar;
    halfword lastrightmostchar;
    short hliststacklevel;

    /* Marks */
    halfword curmark[5];

    /* Fonts */
    fontindex fmemptr;
    internalfontnumber fontptr;

    /* e-TeX state */
    halfword saroot[7];
    halfword sachain;
    quarterword salevel;
    memoryword sanull;
    halfword discptr[4];
    halfword pseudofiles;
    halfword LRptr;
    integer LRproblems;
    smallnumber curdir;
    integer expanddepthcount;

    /* PdfTeX state */
    integer sysobjptr;
    integer objptr;
    integer pdfmemptr;
    integer pdfdestnamesptr;
    integer pdflastxpos;
    integer pdflastypos;
    integer randomseed;
    integer headtab[11];
    integer pdflastobj;
    integer pdflastxform;
    integer pdflastximage;
    integer pdflastximagepages;
    integer pdflastximagecolordepth;
    integer pdfptr;
    longinteger pdfgone;
    longinteger pdfsaveoffset;
    integer zipwritestate;
    integer fixedpdfmajorversion;
    integer fixedpdfminorversion;
    integer fixedpdfobjcompresslevel;
    boolean pdfversionwritten;
    integer fixedpdfoutput;
    boolean fixedpdfoutputset;
    integer fixedgamma;
    integer fixedimagegamma;
    boolean fixedimagehicolor;
    integer fixedimageapplygamma;
    integer fixedpdfdraftmode;
    boolean fixedpdfdraftmodeset;
    boolean initpdfoutput;
    boolean pdfosmode;
    boolean pdfosenable;
    integer pdfoscurobjnum;
    integer pdfosptr;
    halfword pdfosobjidx;
    integer pdfoscntr;
    integer pdfopptr;
    integer pdflastpages;
    integer pdflastpage;
    integer pdflaststream;
    longinteger pdfstreamlength;
    longinteger pdfstreamlengthoffset;
    boolean pdfseekwritelength;
    eightbits pdflastbyte;
    integer pdfpagegroupval;
    integer pdfimageprocset;
    boolean pdftextprocset;
    internalfontnumber pdff;
    scaled pdfh;
    scaled pdfv;
    scaled pdftjstarth;
    scaled pdfdeltah;
    scaled pdforiginh;
    scaled pdforiginv;
    boolean pdfdoingstring;
    boolean pdfdoingtext;
    integer fixeddecimaldigits;
    integer fixedpkresolution;
    integer fixedgentounicode;
    integer fixedinclusioncopyfont;
    integer pdfcurTma;
    integer curs;
    internalfontnumber pdflastf;
    internalfontnumber pdflastfs;
    internalfontnumber pdfdummyfont;
    halfword pdffontlist;
    halfword pdfobjlist;
    halfword pdfxformlist;
    halfword pdfximagelist;
    halfword pdfannotlist;
    halfword pdflinklist;
    halfword pdfdestlist;
    halfword pdfbeadlist;
    halfword lastthread;
    integer pdfobjcount;
    integer pdfxformcount;
    integer pdfximagecount;
    integer pdfcurform;
    integer savedpdfcurform;
    scaled pdfxformwidth;
    scaled pdfxformheight;
    scaled pdfxformdepth;
    integer pdfboxspecmedia;
    integer pdfboxspeccrop;
    integer pdfboxspecbleed;
    integer pdfboxspectrim;
    integer pdfboxspecart;
    integer pdflastannot;
    integer pdflastlink;
    integer pdffirstoutline;
    integer pdflastoutline;
    integer pdfparentoutline;
    halfword pdfinfotoks;
    halfword pdfcatalogtoks;
    integer pdfcatalogopenaction;
    halfword pdfnamestoks;
    halfword pdftrailertoks;
    halfword pdftraileridtoks;
    integer pdfthreadlevel;
    halfword pdflastthreadid;
    boolean pdflastthreadnamedid;
    scaled pdfthreadht;
    scaled pdfthreaddp;
    scaled pdfthreadwd;
    smallnumber pdflinkstackptr;
    pdflinkstackrecord pdflinkstack[pdfmaxlinklevel + 1];
    strnumber outputfilename;
    strnumber pdfresnameprefix;

    /* PRNG state */
    integer randoms[55];
    unsigned char jrandom;

    /* Engine scalars */
    integer totalpages;
    integer line;

    /* xeq_level array (zzzaa in pdftexd.h, 916 bytes) */
    quarterword zzzaa[916];
} texeditor_scalars_t;

/* Per-page checkpoint snapshot */
typedef struct {
    int page_num;
    int valid;
    int needs_ripple;
    texeditor_scalars_t scalars;

    /* VFS source cursor position */
    int vfs_slot;
    int vfs_file_idx;
    size_t vfs_byte_offset;
    size_t vfs_line_start_offset;
    int src_line;

    /* VFS source cursors across all nested input/read slots */
    texeditor_vfs_cursor_t vfs_input_slots[TEXEDITOR_MAX_IN_OPEN];
    texeditor_vfs_cursor_t vfs_read_slots[TEXEDITOR_MAX_READ_SLOTS];

    /* Partitioned .aux/.toc stream state at checkpoint capture time */
    texeditor_aux_snapshot_t *aux_snapshot;

    /* Color stack deep snapshot (xcolor / utils.c colstacks[]) */
    void *colstacks_snapshot;

    /* Virtual mem_pdf position at checkpoint capture */
    size_t pdf_gone_pos;

    /* Leftover contribution list identity */
    int contrib_node_count;
    uint64_t contrib_hash;

    /* Box 255 shipped out on this page */
    uint64_t box255_hash;

    /* Hardware CoW dirty pages recorded during typesetting of this page */
    uint64_t dirty_bitmap[TEXEDITOR_BITMAP_WORDS];
    int dirty_page_count;
    int dirty_page_indices[TEXEDITOR_MAX_DIRTY_PAGES];
    void *delta_buffer;
    size_t delta_capacity;
    int initial_delta_intact;

    /* Full dirty-set snapshot relative to C_1 baseline for O(1) random-access restore */
    int snapshot_page_count;
    void *snapshot_buffer;
    size_t snapshot_capacity;
    uint64_t snapshot_epoch;

    /* Index into texeditor_vfs_edit_log at capture time for carryover mem_src_tag repair */
    uint32_t edit_seq;

    uint64_t capture_time_ns;
} texeditor_checkpoint_t;

/* Lifecycle and Engine Hooks */
void texeditor_arena_init(void);
int  texeditor_arena_is_initialized(void);
int  texeditor_arena_contains(const void *ptr);
void texeditor_arena_on_after_output(void);
void texeditor_arena_on_finish(void);
integer texeditorbeforeshipout(halfword p);
void texeditormaincontrol(void);

/* Checkpoint Save & Restore */
int  texeditor_capture_checkpoint(int page_num);
int  texeditor_restore_checkpoint(int target_page, double *out_latency_us);
void texeditor_arena_ensure_active_keyframe(void);
int  texeditor_check_convergence(int page_num);
void texeditor_invalidate_checkpoints_after(int last_valid_page);
void texeditor_invalidate_checkpoints_from(int first_invalid_page);
int  texeditor_has_c0_checkpoint(void);
void texeditor_arena_adjust_checkpoint_offsets(int vfs_file_idx, size_t offset, size_t delete_len, size_t insert_len);
int  texeditor_find_checkpoint_for_offset(int vfs_file_idx, size_t edit_offset, int requested_page);
int  texeditor_first_changed_page_in_range(int start_page, int end_page);
void texeditor_record_page_vfs_pos(int page_num);
int  texeditor_last_checkpoint_page_for_file(int vfs_file_idx);
int  texeditor_find_anchor_checkpoint_before(int target_page);
int  texeditor_checkpoint_is_valid(int page_num);
texeditor_checkpoint_t *texeditor_get_cp(int page_num);
int  texeditor_get_allocated_checkpoints(void);
int  texeditor_get_total_page_vfs_pos(void);
void texeditor_cow_set_fast_forward_mode(int min_keep_cp, int target_cp);
extern int texeditor_fast_forward_target_cp;
extern int texeditor_retypeset_edit_vfs_file_idx;
extern int texeditor_last_edit_aux_changed;
extern int texeditor_reextract_only;

/* Node tree & vertical list hashers */
uint64_t texeditor_hash_node_tree(halfword p);
uint64_t texeditor_hash_contrib_nodes(void);

/* Dynamic Arena C Heap (arena_malloc) */
void *texeditor_arena_malloc(size_t size);
void *texeditor_arena_realloc(void *ptr, size_t size);
void  texeditor_arena_free(void *ptr);
int   texeditor_arena_is_in_heap(const void *ptr);

#endif /* TEXEDITOR_ARENA_COW_H */
