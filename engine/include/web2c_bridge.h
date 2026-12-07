/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 Yufeng Shen */
#ifndef TEXEDITOR_WEB2C_BRIDGE_H
#define TEXEDITOR_WEB2C_BRIDGE_H

/*
 * web2c_bridge.h — Centralized Web2C / pdfTeX symbolic constants for TeXEditor.
 *
 * Isolates opaque integer offsets, node type codes, whatsit subtypes, and
 * scanner state values generated in build/pdftex-debug/texk/web2c/pdftex*.c.
 * Verify against pdftex0.c / pdftexini.c / pdftex.web when upgrading TeX Live.
 */

/* Web2C null pointers & sentinel flags (pdftex0.c / pdftex.web) */
#define TEXEDITOR_NULL                    (-268435455L)
#define TEXEDITOR_NULL_FLAG               (-1073741824L)

/* Web2C zeqtb[] offsets (verified against pdftex0.c & pdftexini.c) */
#define TEXEDITOR_EQTB_EVERYJOB           27165
#define TEXEDITOR_EQTB_ENDLINECHAR        29325
#define TEXEDITOR_EQTB_HOFFSET            29921
#define TEXEDITOR_EQTB_VOFFSET            29922
#define TEXEDITOR_EQTB_PDFHORIGIN         29924
#define TEXEDITOR_EQTB_PDFVORIGIN         29925
#define TEXEDITOR_EQTB_PDFPAGEWIDTH       29926
#define TEXEDITOR_EQTB_PDFPAGEHEIGHT      29927

/* Web2C curinput.statefield / curinput.indexfield codes */
#define TEXEDITOR_TOKEN_LIST              0
#define TEXEDITOR_NEW_LINE_STATE          33
#define TEXEDITOR_INDEX_PARAMETER         0
#define TEXEDITOR_INDEX_BACKED_UP         3
#define TEXEDITOR_INDEX_MACRO             5

/* Web2C node types (zmem[p].hh.b0) */
#define TEXEDITOR_NODE_HLIST              0
#define TEXEDITOR_NODE_VLIST              1
#define TEXEDITOR_NODE_RULE               2
#define TEXEDITOR_NODE_LIGATURE           6
#define TEXEDITOR_NODE_WHATSIT            8
#define TEXEDITOR_NODE_MATH               9
#define TEXEDITOR_NODE_GLUE               10
#define TEXEDITOR_NODE_KERN               11
#define TEXEDITOR_NODE_PENALTY            12
#define TEXEDITOR_NODE_MARGIN_KERN        40

/* Web2C glue leader subtypes (zmem[p].hh.b1) */
#define TEXEDITOR_LEADERS_A               100
#define TEXEDITOR_LEADERS_C               101

/* Web2C / pdfTeX whatsit node subtypes (zmem[p].hh.b1) */
#define TEXEDITOR_WHATSIT_SPECIAL         3
#define TEXEDITOR_WHATSIT_LANGUAGE        4
#define TEXEDITOR_WHATSIT_PDF_LITERAL     7
#define TEXEDITOR_WHATSIT_PDF_LATELITERAL 8
#define TEXEDITOR_WHATSIT_PDF_REFXFORM    12
#define TEXEDITOR_WHATSIT_PDF_REFXIMAGE   14
#define TEXEDITOR_WHATSIT_PDF_SAVE_POS    23
#define TEXEDITOR_WHATSIT_PDF_COLORSTACK  40
#define TEXEDITOR_WHATSIT_PDF_SETMATRIX   41
#define TEXEDITOR_WHATSIT_PDF_SAVE        42
#define TEXEDITOR_WHATSIT_PDF_RESTORE     43

#endif /* TEXEDITOR_WEB2C_BRIDGE_H */
