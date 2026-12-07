/*
Copyright 2004-2014 Han The Thanh, <thanh@pdftex.org>

This file is free software; you can redistribute it and/or modify it
under the terms of the GNU General Public License as published by Free
Software Foundation; either version 2 of the License, or (at your option)
any later version.

This file is distributed in the hope that it will be useful, but WITHOUT
ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License
for more details.

You should have received a copy of the GNU General Public License along
with this program.  If not, see <http://www.gnu.org/licenses/>.


*/

#include "ptexlib.h"
#include "avl.h"

static struct avl_table *PdfObjTree[pdfobjtypemax + 1] =
    { NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL };
static integer PdfObjTreeHead[pdfobjtypemax + 1];
static int PdfObjTreeDirty[pdfobjtypemax + 1];
static int PdfObjTreeInRebuild = 0;

typedef struct {
    int t;
    integer int0;
    integer objptr;
} pdf_obj_journal_entry_t;

#define PDF_OBJ_JOURNAL_MAX 65536
static pdf_obj_journal_entry_t PdfObjJournal[PDF_OBJ_JOURNAL_MAX];
static int PdfObjJournalCount = 0;
static int PdfObjJournalOverflow = 0;
static integer PdfObjTreeBaseSysObjPtr = 0;
static integer PdfObjTreeCurSysObjPtr = 0;

/**********************************************************************/
/* memory management functions for AVL */

static void *avl_xmalloc(struct libavl_allocator *allocator, size_t size)
{
    assert(allocator != NULL && size > 0);
    return xmalloc(size);
}

static void avl_xfree(struct libavl_allocator *allocator, void *block)
{
    assert(allocator != NULL && block != NULL);
    xfree(block);
}

struct libavl_allocator avl_xallocator = {
    avl_xmalloc,
    avl_xfree
};

/**********************************************************************/
/* general AVL comparison functions */

int comp_int_entry(const void *pa, const void *pb, void *p)
{
    cmp_return(*(const int *) pa, *(const int *) pb);
    return 0;
}

int comp_string_entry(const void *pa, const void *pb, void *p)
{
    return strcmp((const char *) pa, (const char *) pb);
}

/**********************************************************************/
/* One AVL tree for each obj_type 0...pdfobjtypemax */


typedef struct oentry_ {
    integer int0;
    integer objptr;
} oentry;

/* AVL sort oentry into avl_table[] */

static int compare_info(const void *pa, const void *pb, void *param)
{
    integer a, b;
    int as, ae, bs, be, al, bl;

    a = ((const oentry *) pa)->int0;
    b = ((const oentry *) pb)->int0;
    if (a < 0 && b < 0) {       /* string comparison */
        as = strstart[-a];
        ae = strstart[-a + 1];  /* start of next string in pool */
        bs = strstart[-b];
        be = strstart[-b + 1];
        al = ae - as;
        bl = be - bs;
        if (al < bl)            /* compare first by string length */
            return -1;
        if (al > bl)
            return 1;
        for (; as < ae; as++, bs++) {
            if (strpool[as] < strpool[bs])
                return -1;
            if (strpool[as] > strpool[bs])
                return 1;
        }
    } else {                    /* integer comparison */
        if (a < b)
            return -1;
        if (a > b)
            return 1;
    }
    return 0;
}

void avlputobj(integer objptr, integer t)
{
    static void **pp;
    static oentry *oe;

    if (!PdfObjTreeInRebuild && t >= 0 && t <= pdfobjtypemax) {
        PdfObjTreeCurSysObjPtr = objptr;
    }

    if (PdfObjTree[t] == NULL) {
        PdfObjTree[t] = avl_create(compare_info, NULL, &avl_xallocator);
        if (PdfObjTree[t] == NULL)
            pdftex_fail("avlstuff.c: avl_create() PdfObjTree failed");
    }
    oe = xtalloc(1, oentry);
    oe->int0 = objtab[objptr].int0;
    oe->objptr = objptr;        /* allows to relocate objtab */
    pp = avl_probe(PdfObjTree[t], oe);
    if (pp == NULL)
        pdftex_fail("avlstuff.c: avl_probe() out of memory in insertion");
    if (*pp != oe) {
        xfree(oe);
    } else if (!PdfObjTreeInRebuild && t >= 0 && t <= pdfobjtypemax) {
        PdfObjTreeDirty[t] = 1;
        if (!PdfObjJournalOverflow && PdfObjJournalCount < PDF_OBJ_JOURNAL_MAX) {
            PdfObjJournal[PdfObjJournalCount].t = (int)t;
            PdfObjJournal[PdfObjJournalCount].int0 = oe->int0;
            PdfObjJournal[PdfObjJournalCount].objptr = objptr;
            PdfObjJournalCount++;
        } else {
            PdfObjJournalOverflow = 1;
        }
    }
}


/* replacement for linear search pascal function "find_obj()" */

integer avlfindobj(integer t, integer i, integer byname)
{
    static oentry *p;
    static oentry tmp;

    if (byname > 0)
        tmp.int0 = -i;
    else
        tmp.int0 = i;
    if (PdfObjTree[t] == NULL)
        return 0;
    p = (oentry *) avl_find(PdfObjTree[t], &tmp);
    if (p == NULL)
        return 0;
    return p->objptr;
}

/**********************************************************************/

struct avl_table *mf_tree = NULL;

typedef struct {
    char *tfm_name;
    internalfontnumber fontnum;
} mf_entry;

/**********************************************************************/
/* TeXEditor: rebuild PdfObjTree[] from Arena-restored objtab/headtab */

static void texeditor_destroy_oentry(void *pa, void *pb)
{
    oentry *p = (oentry *) pa;
    (void) pb;
    xfree(p);
}

void texeditor_rewind_pdf_obj_trees(integer target_sysobjptr, const integer *target_headtab)
{
    int t;
    if (PdfObjJournalOverflow ||
        target_sysobjptr < PdfObjTreeBaseSysObjPtr ||
        target_sysobjptr > PdfObjTreeCurSysObjPtr) {
        return;
    }
    while (PdfObjJournalCount > 0 &&
           PdfObjJournal[PdfObjJournalCount - 1].objptr > target_sysobjptr) {
        PdfObjJournalCount--;
        t = PdfObjJournal[PdfObjJournalCount].t;
        if (t >= 0 && t <= pdfobjtypemax && PdfObjTree[t] != NULL) {
            oentry tmp;
            oentry *victim;
            tmp.int0 = PdfObjJournal[PdfObjJournalCount].int0;
            tmp.objptr = PdfObjJournal[PdfObjJournalCount].objptr;
            victim = (oentry *) avl_delete(PdfObjTree[t], &tmp);
            if (victim != NULL) {
                xfree(victim);
            }
        }
    }
    PdfObjTreeCurSysObjPtr = target_sysobjptr;
    for (t = 0; t <= pdfobjtypemax; t++) {
        PdfObjTreeHead[t] = (t >= 1 && target_headtab != NULL) ? target_headtab[t] : 0;
        PdfObjTreeDirty[t] = 0;
    }
}

void texeditor_rebuild_pdf_obj_trees(void)
{
    int t;
    int any_rebuilt = 0;

    PdfObjTreeInRebuild = 1;
    for (t = 0; t <= pdfobjtypemax; t++) {
        integer cur_head = (t >= 1) ? headtab[t] : 0;
        if (!PdfObjTreeDirty[t] && PdfObjTreeHead[t] == cur_head &&
            (cur_head == 0 || PdfObjTree[t] != NULL)) {
            continue;
        }
        any_rebuilt = 1;
        if (PdfObjTree[t] != NULL) {
            avl_destroy(PdfObjTree[t], texeditor_destroy_oentry);
            PdfObjTree[t] = NULL;
        }
        if (t >= 1) {
            integer k = cur_head;
            while (k > 0 && k <= sysobjptr) {
                avlputobj(k, t);
                k = objtab[k].int1;
            }
        }
        PdfObjTreeHead[t] = cur_head;
        PdfObjTreeDirty[t] = 0;
    }
    PdfObjTreeInRebuild = 0;
    if (any_rebuilt) {
        PdfObjJournalCount = 0;
        PdfObjJournalOverflow = 0;
        PdfObjTreeBaseSysObjPtr = sysobjptr;
        PdfObjTreeCurSysObjPtr = sysobjptr;
    }
}

/**********************************************************************/
