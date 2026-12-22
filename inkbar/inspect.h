// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Edward Coleridge Smith
//
// Reports what lies under regions of a page, and what a file carries besides
// its pages, for the redaction check. Reports hold numbers and booleans only,
// never text from the file.

#ifndef INKBAR_INSPECT_H_
#define INKBAR_INSPECT_H_

#include "public/fpdfview.h"

#ifdef __cplusplus
extern "C" {
#endif

// A UTF-8 JSON report in a malloc'd buffer the caller frees with
// INK_Inspect_Free, or NULL when it could not inspect: no such page, a NULL
// quad pointer with a nonzero count, a quad that is not finite, a page whose
// box is not finite, a form nested past PDFium's parse limit of 40, a region
// PDFium's path redactor cannot use, or a page whose sampling tests need
// more work than one call allows (see the README). NULL never stands for
// "nothing found"; treat it as a failed check.
//
// |quads|: |count| quads of 8 floats each (x1,y1 ... x4,y4: upper left, upper
// right, lower left, lower right, as /QuadPoints), in page user space. One
// region per quad, kind "region". With |count| 0 the report lists candidates
// instead: every REDACT annotation (its /QuadPoints, else its /Rect, kind
// "redact-annotation"), filled boxes in the page content (kind "filled-box")
// and Square, Highlight and Stamp annotations drawn as one opaque filled
// rectangle (kind "annotation-box"), each with the counts under it.
//
// { "regions": [ { "index": 0, "rect": [l,b,r,t], "kind": "region",
//     "textChars": 0, "imagesNotBlank": 0, "paths": 0, "patternContent": 0,
//     "annotationText": 0, "annotationImages": 0 } ] }
char* INK_Inspect_Page(FPDF_DOCUMENT doc,
                       int page_index,
                       const float* quads,
                       int count);

// Flags for INK_Inspect_PageEx.
//
// With regions: forms tagged /INKB_Overlay are still kept out of the counts
// above, and what they hold is reported in three more fields of each region:
// "markedTextChars" (text, in annotation appearances too),
// "markedImagesNotBlank" (images, likewise) and "markedPaths" (paths,
// shadings, and what the cells of tiling patterns hold). A file from
// elsewhere can carry the tag on a form that is no overlay, so a region with
// a marked count is not known to be clear. Without regions the flag does
// nothing: the candidates' counts trust no /INKB_Overlay.
#define INK_INSPECT_COUNT_MARKED 1
// Without regions: more candidates, after those INK_Inspect_Page lists.
//   "annotation-shape": a Square, Circle or Polygon annotation with an
//     interior colour that is not near white (every channel at least 245 of
//     255), unless it is listed as "annotation-box" already. Its /Rect;
//   "annotation-ink": an Ink annotation. Its /Rect, or a box around its
//     strokes when that has no width or no height;
//   "overlay": a form in the page content, at any depth, tagged
//     /INKB_Overlay, whatever it draws. Its /BBox on the page. The three
//     "marked" fields above say what the form itself holds there: text drawn
//     and then covered inside one form lies under nothing else.
// With regions the flag does nothing. A Square drawn as one opaque box is an
// "annotation-box" whatever its colour, near white included, as without it.
#define INK_INSPECT_WIDE_CANDIDATES 2

// As INK_Inspect_Page, with |flags|. With flags 0 it returns exactly what
// INK_Inspect_Page returns. With any flag, a form in an annotation tagged
// /INKB_PageCopy counts both in the page's coordinates, as it does there, and
// where the annotation shows it, so what it holds can count twice. NULL also
// for a flag not named above.
char* INK_Inspect_PageEx(FPDF_DOCUMENT doc,
                         int page_index,
                         const float* quads,
                         int count,
                         int flags);

// What the file carries besides its pages. |bytes| are the file's bytes, for
// counting its revisions; the rest is read from |doc|.
//
// { "revisions": 1, "info": false, "xmp": false, "attachments": 0,
//   "scripts": false, "hiddenLayers": false, "signed": false }
char* INK_Inspect_File(FPDF_DOCUMENT doc,
                       const unsigned char* bytes,
                       unsigned long size);

// Frees a report. NULL is a no-op.
void INK_Inspect_Free(char* report);

#ifdef __cplusplus
}  // extern "C"
#endif

// For Inkbar's own sources; inkbar.h leaves it out.
#if defined(__cplusplus) && !defined(INKBAR_INKBAR_H_)
#include <array>
#include <vector>

class CPDF_Page;

namespace inkbar {
// What INK_Redact_Unremovable asks, of |quads| (8 floats each, as
// /QuadPoints) on |page|: 1 when something the apply cannot rewrite is
// painted under one, 0 when nothing is, -1 when it could not look.
int UnremovableUnderQuads(CPDF_Page* page,
                          const std::vector<std::array<float, 8>>& quads);
}  // namespace inkbar
#endif

#endif  // INKBAR_INSPECT_H_
