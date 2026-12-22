// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Edward Coleridge Smith
//
// Installs a caller-drawn appearance stream on an annotation, stores
// Inkbar's annotation data beside it, and gives what an update of an
// annotation in place needs beyond PDFium's own setters: a key removed, the
// annotation moved to the end of its page's /Annots, and its pop-up.
//
// An INK_APPEARANCE is a Form XObject being built. INK_Appearance_New starts
// one; the Add functions name resources its content uses;
// INK_Annot_SetAppearance installs it as an annotation's normal appearance, or
// INK_Appearance_AddForm nests it in another. Install, nest or free every
// appearance before closing its document. Every int result is 1 for success
// and 0 for failure.
//
// Resource names must match [A-Za-z0-9]+ and base font names [A-Za-z0-9-]+;
// the Add functions fail for any other name.
//
// Nothing here deletes objects. A replaced appearance, replaced data, and the
// fonts, images, page forms and nested child forms of an appearance freed
// without being installed stay in the document as unreferenced objects. A full
// save leaves them out; an incremental save carries them.

#ifndef INKBAR_APPEARANCE_H_
#define INKBAR_APPEARANCE_H_

#include <stddef.h>

#include "public/fpdfview.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ink_appearance_t INK_APPEARANCE;

// A Form XObject with /BBox [left bottom right top], an identity /Matrix, the
// content Flate-compressed and an empty /Resources. A nonzero
// |transparency_group| adds /Group << /S /Transparency >>. Returns NULL for a
// NULL document, an empty or non-finite box, or NULL content with a nonzero
// length. Nothing is added to the document until the appearance is installed
// or nested.
INK_APPEARANCE* INK_Appearance_New(FPDF_DOCUMENT doc,
                                   float left,
                                   float bottom,
                                   float right,
                                   float top,
                                   const unsigned char* content,
                                   size_t content_len,
                                   int transparency_group);

// /Resources /Font /<name>: a Type1 font with /BaseFont /<base_font> and
// /Encoding /WinAnsiEncoding. The document holds one such font object per base
// font, shared by every appearance that names it.
int INK_Appearance_AddFont(INK_APPEARANCE* a,
                           const char* name,
                           const char* base_font);

// /Resources /ExtGState /<name> << /ca fill /CA stroke >>. A negative value
// leaves its key out. Fails for a value above 1 or not a number.
int INK_Appearance_AddOpacity(INK_APPEARANCE* a,
                              const char* name,
                              float fill,
                              float stroke);

// /Resources /ExtGState /<name> << /BM /Normal >> for |mode| 0 or
// << /BM /Multiply >> for |mode| 1, so an appearance can draw with the blend
// mode a file's own appearance used: a highlight multiplied over the page
// leaves the text under it readable, where an opaque one hides it. The content
// applies it with /<name> gs, which sets the blend mode alone and leaves the
// opacity as it was, so it composes with an INK_Appearance_AddOpacity state
// applied before or after it. As with any graphics state, the blend applies to
// what the content paints after the gs until a Q restores the state saved by
// the matching q, or another gs sets the blend mode: the content draws the
// scope with q and Q around the items that blend. Fails for any other mode.
// A name already used replaces the earlier state.
int INK_Appearance_AddBlend(INK_APPEARANCE* a, const char* name, int mode);

// /Resources /XObject /<name>: an image XObject from PNG (|format| 0) or JPEG
// (|format| 1) bytes. A PNG's alpha becomes an /SMask. The image, and its
// /SMask when it has one, is marked /Interpolate true, so viewers that honour
// the entry smooth it when enlarged. Images already in the document are left
// alone. Fails when the bytes do not decode as the format.
int INK_Appearance_AddImage(INK_APPEARANCE* a,
                            const char* name,
                            int format,
                            const unsigned char* data,
                            size_t len);

// /Resources /XObject /<name>: a Form XObject of the page's content and
// resources, with the page box as /BBox and /INKB_PageCopy true, which tells
// the redaction check to read it in the page's own coordinates. The document
// holds one per page, shared by every appearance that names it. It is a copy
// of the page as it was at the first INK_Appearance_AddPage for that page in
// that document, and does not follow later changes to the page.
int INK_Appearance_AddPage(INK_APPEARANCE* a, const char* name, int page_index);

// /Resources /XObject /<name>: |child|'s stream. Takes |child| whether or not
// it succeeds; do not use or free it afterwards. Fails when |child| is NULL,
// is |a| (which it then leaves alone), or belongs to another document.
int INK_Appearance_AddForm(INK_APPEARANCE* a,
                           const char* name,
                           INK_APPEARANCE* child);

// Frees an appearance that was neither installed nor nested. NULL is a no-op.
void INK_Appearance_Free(INK_APPEARANCE* a);

// Sets the annotation's /AP to << /N stream >>, replacing any /AP it had,
// removes its /AS (a stream /N has no states), and sets its /Rect to the
// appearance's box. Takes |a| whether or not it succeeds.
// Fails when the annotation belongs to another document than |a|.
int INK_Annot_SetAppearance(FPDF_ANNOTATION annot, INK_APPEARANCE* a);

// Stores |len| bytes as an indirect Flate stream under the annotation's
// /INKB_Gloss key, replacing what was there. A |len| of 0 removes the key.
int INK_Annot_SetData(FPDF_ANNOTATION annot,
                      const unsigned char* json,
                      size_t len);

// Removes |key| (a name's bytes, without the slash) from the annotation's own
// dictionary. It is for markup annotations: a widget (/Subtype /Widget) is
// refused whatever the key, since a widget merged with its field would lose
// the field's /T, /FT, /Kids, /V, /DV, /Ff or /Opt. Returns 1 when the key
// was there, 0 when it was not (nothing is changed), and -1 on bad input: a
// NULL handle or one whose annotation is gone, a widget, a NULL or empty
// key, or one of the keys an annotation cannot lose: /Type, /Subtype, /Rect
// (without them it is no annotation), /P (its page) and /Parent (a pop-up's
// parent). Removing /AP removes
// every appearance; to drop only the rollover and down appearances, install
// a normal one with INK_Annot_SetAppearance, which replaces the whole /AP.
// Nothing else is touched: the value removed stays in the document while
// anything else refers to it, and a full save leaves it out otherwise.
int INK_Annot_RemoveKey(FPDF_ANNOTATION annot, const char* key);

// Writes /RD [left top right bottom] on the annotation, replacing any /RD it
// had: the insets from /Rect to the box the annotation draws, in the order
// ISO 32000 gives them (the left, top, right and bottom differences between
// /Rect and the boundaries of the square, circle, text box or caret). For a
// FreeText, Square, Circle or Caret only; any other subtype (a widget
// included), a value that is negative or not finite, or a NULL handle or one
// whose annotation is gone is refused and nothing is written. Whether the
// insets fit inside /Rect is the caller's to keep. Returns 1 when written,
// -1 when refused. Writes nothing else.
int INK_Annot_SetFringe(FPDF_ANNOTATION annot,
                        float left,
                        float top,
                        float right,
                        float bottom);

// Moves the annotation's entry to the end of |page|'s /Annots, keeping its
// object, its object number and every other entry's order; the handle stays
// valid. Returns 1 on success, also when it is already last (then nothing is
// written), and 0 when the annotation is not of |page|, is written inline
// in /Annots (it has no object of its own), or is listed there more than
// once. Places in /Annots after the old one move down by one, so a caller
// holding places (INK_Annot_Draw's |annot_index|, a report's "index") reads
// the page again. When pages share one indirect /Annots array, the move
// reorders it for every page that uses it, and the places on those pages
// shift too. PDFium keeps no list of a page's annotations to go stale:
// a render lists them afresh, and one under way (INK_Render_Start) has
// already listed them.
int INK_Annot_MoveToEnd(FPDF_PAGE page, FPDF_ANNOTATION annot);

// The annotation's /Popup as a handle on |page|, closed with
// FPDFPage_CloseAnnot; NULL unless /Popup is a reference to another object
// that is a dictionary with /Subtype /Popup and is listed in |page|'s
// /Annots exactly once, as a reference. So a /Popup that names the
// annotation itself, one written inline, one not on the page, one listed
// twice and one that is no pop-up give NULL, as do a NULL handle, one whose
// annotation is gone and an annotation of another page. Never writes to the
// document.
FPDF_ANNOTATION INK_Annot_Popup(FPDF_PAGE page, FPDF_ANNOTATION annot);

#ifdef __cplusplus
}  // extern "C"
#endif

// For Inkbar's own sources; inkbar.h leaves it out.
#if defined(__cplusplus) && !defined(INKBAR_INKBAR_H_)
#include <stdint.h>

#include "core/fxcrt/retain_ptr.h"

class CPDF_Document;
class CPDF_Stream;

// For Inkbar's other C++ files: the document and the not yet installed stream
// of an appearance. NULL for a NULL appearance.
namespace inkbar {
CPDF_Document* AppearanceDocument(const INK_APPEARANCE* a);
RetainPtr<CPDF_Stream> AppearanceStream(const INK_APPEARANCE* a);
// Makes the next INK_Appearance_AddPage for the page with object number
// |page_objnum| copy the page afresh, after its content has changed.
void ForgetPageCopy(CPDF_Document* doc, uint32_t page_objnum);
}  // namespace inkbar
#endif

#endif  // INKBAR_APPEARANCE_H_
