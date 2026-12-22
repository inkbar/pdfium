// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Edward Coleridge Smith
//
// Every function a native program can call in libinkbar-pdfium.a: PDFium's C
// API, Inkbar's module headers and the functions of shim.c. For C and C++.
// The include path must hold the directories inkbar/ and public/.
//
// Threads: every call must be made from one thread per process. PDFium keeps
// its globals per thread in this build, but Inkbar's own state (the
// registered fonts and the log of missing ones) belongs to the process, with
// no lock. To work on several documents at once, run several processes.
//
// Call INK_Init once, before anything else.

#ifndef INKBAR_INKBAR_H_
#define INKBAR_INKBAR_H_

#include <stddef.h>

#include "public/epdf_action.h"
#include "public/epdf_annot.h"
#include "public/epdf_attachment.h"
#include "public/epdf_capture.h"
#include "public/epdf_catalog.h"
#include "public/epdf_digest.h"
#include "public/epdf_doc.h"
#include "public/epdf_edit.h"
#include "public/epdf_flatten.h"
#include "public/epdf_font.h"
#include "public/epdf_form.h"
#include "public/epdf_layer.h"
#include "public/epdf_measure.h"
#include "public/epdf_named_pages.h"
#include "public/epdf_outline.h"
#include "public/epdf_pieceinfo.h"
#include "public/epdf_png.h"
#include "public/epdf_ppo.h"
#include "public/epdf_progressive.h"
#include "public/epdf_redact.h"
#include "public/epdf_save.h"
#include "public/epdf_signature.h"
#include "public/epdf_text.h"
#include "public/epdf_view.h"
#include "public/fpdf_annot.h"
#include "public/fpdf_attachment.h"
#include "public/fpdf_catalog.h"
#include "public/fpdf_dataavail.h"
#include "public/fpdf_doc.h"
#include "public/fpdf_edit.h"
#include "public/fpdf_ext.h"
#include "public/fpdf_flatten.h"
#include "public/fpdf_formfill.h"
#include "public/fpdf_fwlevent.h"
#include "public/fpdf_javascript.h"
#include "public/fpdf_ppo.h"
#include "public/fpdf_progressive.h"
#include "public/fpdf_save.h"
#include "public/fpdf_searchex.h"
#include "public/fpdf_signature.h"
#include "public/fpdf_structtree.h"
#include "public/fpdf_sysfontinfo.h"
#include "public/fpdf_text.h"
#include "public/fpdf_thumbnail.h"
#include "public/fpdf_transformpage.h"
#include "public/fpdfview.h"

#include "inkbar/annots.h"
#include "inkbar/appearance.h"
#include "inkbar/fonts.h"
#include "inkbar/form.h"
#include "inkbar/inspect.h"
#include "inkbar/links.h"
#include "inkbar/redact.h"
#include "inkbar/render.h"
#include "inkbar/sanitize.h"
#include "inkbar/text.h"

#ifdef __cplusplus
extern "C" {
#endif

// Starts PDFium and gives it Inkbar's font source. Use it in place of
// FPDF_InitLibrary and FPDF_InitLibraryWithConfig.
void INK_Init(void);

// Ends what INK_Init started. Close every document first.
void INK_Destroy(void);

// A saved file, in memory.
typedef struct InkWriter InkWriter;

// Saves |doc| to memory. |flags| as FPDF_SaveAsCopy takes them. The caller
// frees the result with INK_WriterFree. Returns NULL on failure.
InkWriter* INK_Save(FPDF_DOCUMENT doc, unsigned long flags);

// The saved bytes, which |w| owns, and their number.
unsigned char* INK_WriterData(InkWriter* w);
size_t INK_WriterSize(InkWriter* w);

// Frees a saved file. NULL is a no-op.
void INK_WriterFree(InkWriter* w);

// Form-fill callbacks for FPDFDOC_InitFormFillEnvironment that do nothing:
// AcroForm only, no XFA, no JavaScript. The caller frees them with
// INK_FreeFormFillInfo, after the form-fill environment is closed. Returns
// NULL on failure.
FPDF_FORMFILLINFO* INK_NewFormFillInfo(void);
void INK_FreeFormFillInfo(FPDF_FORMFILLINFO* info);

#ifdef __cplusplus
}  // extern "C"
#endif

#endif  // INKBAR_INKBAR_H_
