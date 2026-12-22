// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Edward Coleridge Smith
//
// The smoke test of the native library. Usage: smoke-native <file.pdf>, a PDF
// whose first page holds text. Every call is made from main's thread, as
// inkbar.h asks. Exits 1 with a message at the first failed expectation.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "inkbar/inkbar.h"

#define EXPECT(condition)                                               \
  do {                                                                  \
    if (!(condition)) {                                                 \
      fprintf(stderr, "smoke-native: line %d: expected %s\n", __LINE__, \
              #condition);                                              \
      exit(1);                                                          \
    }                                                                   \
  } while (0)

typedef struct {
  unsigned char* data;
  size_t size;
} Bytes;

static Bytes ReadFile(const char* path) {
  FILE* file = fopen(path, "rb");
  if (!file) {
    fprintf(stderr, "smoke-native: cannot open %s\n", path);
    exit(1);
  }
  EXPECT(fseek(file, 0, SEEK_END) == 0);
  long size = ftell(file);
  EXPECT(size > 0);
  rewind(file);
  Bytes bytes = {malloc((size_t)size), (size_t)size};
  EXPECT(bytes.data);
  EXPECT(fread(bytes.data, 1, bytes.size, file) == bytes.size);
  fclose(file);
  return bytes;
}

static FPDF_DOCUMENT Open(Bytes bytes) {
  FPDF_DOCUMENT doc = FPDF_LoadMemDocument64(bytes.data, bytes.size, NULL);
  EXPECT(doc);
  return doc;
}

// Saves |doc| and returns a copy of the bytes.
static Bytes Save(FPDF_DOCUMENT doc) {
  InkWriter* writer = INK_Save(doc, FPDF_NO_INCREMENTAL);
  EXPECT(writer);
  Bytes bytes = {malloc(INK_WriterSize(writer)), INK_WriterSize(writer)};
  EXPECT(bytes.data && bytes.size > 0);
  memcpy(bytes.data, INK_WriterData(writer), bytes.size);
  INK_WriterFree(writer);
  return bytes;
}

// The number |key| has where it first appears in |report|.
static int Field(const char* report, const char* key) {
  char quoted[64];
  snprintf(quoted, sizeof(quoted), "\"%s\":", key);
  const char* at = strstr(report, quoted);
  if (!at) {
    fprintf(stderr, "smoke-native: no %s in %s\n", key, report);
    exit(1);
  }
  return atoi(at + strlen(quoted));
}

static FS_QUADPOINTSF QuadOf(FS_RECTF r) {
  FS_QUADPOINTSF quad = {r.left, r.top,    r.right, r.top,
                         r.left, r.bottom, r.right, r.bottom};
  return quad;
}

static FS_RECTF PageRect(FPDF_PAGE page) {
  FS_RECTF rect = {0, FPDF_GetPageHeightF(page), FPDF_GetPageWidthF(page), 0};
  return rect;
}

// The text characters INK_Inspect_Page counts under |rect| on page 0.
static int TextUnder(FPDF_DOCUMENT doc, FS_RECTF rect) {
  FS_QUADPOINTSF quad = QuadOf(rect);
  char* report = INK_Inspect_Page(doc, 0, &quad.x1, 1);
  EXPECT(report);
  int count = Field(report, "textChars");
  INK_Inspect_Free(report);
  return count;
}

static FPDF_ANNOTATION AddMark(FPDF_PAGE page, FS_RECTF rect) {
  FPDF_ANNOTATION mark = FPDFPage_CreateAnnot(page, FPDF_ANNOT_REDACT);
  EXPECT(mark);
  EXPECT(FPDFAnnot_SetRect(mark, &rect));
  FS_QUADPOINTSF quad = QuadOf(rect);
  EXPECT(FPDFAnnot_AppendAttachmentPoints(mark, &quad));
  return mark;
}

static void Apply(FPDF_DOCUMENT doc, FPDF_PAGE page, FPDF_ANNOTATION mark) {
  unsigned removed = 0;
  unsigned left = 0;
  EXPECT(INK_Redact_ApplyPage(doc, page, &mark, 1, &removed, &left) == 1);
  EXPECT(left == 0);
}

static void ReadsAFile(Bytes file) {
  FPDF_DOCUMENT doc = Open(file);
  EXPECT(FPDF_GetPageCount(doc) >= 1);

  InkText* text = INK_Text_Page(doc, 0);
  EXPECT(text);
  EXPECT(INK_Text_Count(text) > 0);
  INK_Text_Free(text);

  char* report = INK_Inspect_File(doc, file.data, file.size);
  EXPECT(report);
  EXPECT(strstr(report, "\"revisions\""));
  INK_Inspect_Free(report);
  FPDF_CloseDocument(doc);
}

static void RedactsAPage(Bytes file) {
  FPDF_DOCUMENT doc = Open(file);
  FPDF_PAGE page = FPDF_LoadPage(doc, 0);
  EXPECT(page);
  FS_RECTF whole = PageRect(page);
  EXPECT(TextUnder(doc, whole) > 0);

  FPDF_ANNOTATION mark = AddMark(page, whole);
  Apply(doc, page, mark);
  FPDFPage_CloseAnnot(mark);
  FPDF_ClosePage(page);
  Bytes saved = Save(doc);
  FPDF_CloseDocument(doc);

  doc = Open(saved);
  EXPECT(TextUnder(doc, whole) == 0);
  FPDF_CloseDocument(doc);
  free(saved.data);
}

static void ImportsAPage(Bytes file) {
  FPDF_DOCUMENT source = Open(file);
  FPDF_DOCUMENT merged = FPDF_CreateNewDocument();
  EXPECT(merged);
  EXPECT(FPDF_ImportPages(merged, source, "1", 0));
  EXPECT(FPDF_GetPageCount(merged) == 1);
  FPDF_CloseDocument(merged);
  FPDF_CloseDocument(source);
}

static unsigned Occurrences(const char* text, const char* what) {
  unsigned count = 0;
  for (const char* at = text; (at = strstr(at, what)); at += strlen(what))
    ++count;
  return count;
}

// INK_Inspect_PageEx over |rect| on page 0, or the candidates without one.
static char* InspectEx(FPDF_DOCUMENT doc, const FS_RECTF* rect, int flags) {
  FS_QUADPOINTSF quad = QuadOf(rect ? *rect : (FS_RECTF){0, 0, 0, 0});
  char* report =
      INK_Inspect_PageEx(doc, 0, rect ? &quad.x1 : NULL, rect ? 1 : 0, flags);
  EXPECT(report);
  return report;
}

// With no flags the two calls answer alike.
static void ExpectSameReport(FPDF_DOCUMENT doc, const FS_RECTF* rect) {
  FS_QUADPOINTSF quad = QuadOf(rect ? *rect : (FS_RECTF){0, 0, 0, 0});
  char* plain = INK_Inspect_Page(doc, 0, rect ? &quad.x1 : NULL, rect ? 1 : 0);
  char* flagged = InspectEx(doc, rect, 0);
  EXPECT(plain);
  EXPECT(strcmp(plain, flagged) == 0);
  EXPECT(!strstr(flagged, "marked"));
  INK_Inspect_Free(plain);
  INK_Inspect_Free(flagged);
}

// An overlay's own drawing is reported apart with INK_INSPECT_COUNT_MARKED,
// and counts as any other content once its tag is gone.
static void CountsMarkedContent(Bytes file) {
  FPDF_DOCUMENT doc = Open(file);
  FPDF_PAGE page = FPDF_LoadPage(doc, 0);
  EXPECT(page);
  FS_RECTF whole = PageRect(page);
  ExpectSameReport(doc, &whole);

  char content[160];
  int length = snprintf(content, sizeof(content),
                        "0 g 0 0 %g %g re f 1 g BT /F1 12 Tf 20 20 Td (ID 123) "
                        "Tj ET",
                        whole.right, whole.top);
  INK_APPEARANCE* overlay =
      INK_Appearance_New(doc, 0, 0, whole.right, whole.top,
                         (const unsigned char*)content, (size_t)length, 0);
  EXPECT(overlay);
  EXPECT(INK_Appearance_AddFont(overlay, "F1", "Helvetica"));
  FPDF_ANNOTATION mark = AddMark(page, whole);
  EXPECT(INK_Redact_SetOverlay(doc, mark, overlay) == 1);
  Apply(doc, page, mark);
  FPDFPage_CloseAnnot(mark);
  FPDF_ClosePage(page);
  Bytes saved = Save(doc);
  FPDF_CloseDocument(doc);

  doc = Open(saved);
  EXPECT(TextUnder(doc, whole) == 0);
  ExpectSameReport(doc, &whole);
  char* report = InspectEx(doc, &whole, INK_INSPECT_COUNT_MARKED);
  EXPECT(Field(report, "textChars") == 0);
  EXPECT(Field(report, "paths") == 0);
  EXPECT(Field(report, "markedTextChars") == 6);
  EXPECT(Field(report, "markedImagesNotBlank") == 0);
  EXPECT(Field(report, "markedPaths") == 1);
  INK_Inspect_Free(report);

  // The tagged form is a candidate, whatever it draws.
  ExpectSameReport(doc, NULL);
  report = InspectEx(doc, NULL, 0);
  EXPECT(Occurrences(report, "\"overlay\"") == 0);
  INK_Inspect_Free(report);
  report = InspectEx(doc, NULL, INK_INSPECT_WIDE_CANDIDATES);
  EXPECT(Occurrences(report, "\"overlay\"") == 1);
  INK_Inspect_Free(report);

  EXPECT(INK_Redact_ClearOverlayTags(doc) == 1);
  EXPECT(TextUnder(doc, whole) == 6);
  EXPECT(INK_Redact_ClearOverlayTags(doc) == 0);
  EXPECT(INK_Redact_ClearOverlayTags(NULL) == -1);
  // A flag this version does not know fails, rather than go unheeded.
  EXPECT(!INK_Inspect_PageEx(doc, 0, NULL, 0, 1 << 30));
  FPDF_CloseDocument(doc);
  free(saved.data);
}

// A tagged form that paints with a tiling pattern whose cell holds text, and
// the page painting with the same pattern after it: each is reported, the
// first as marked content, the second as it is without the tag.
static void CountsMarkedPatterns(void) {
  static const char kPdf[] =
      "%PDF-1.7\n"
      "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n"
      "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n"
      "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] "
      "/Contents 4 0 R /Resources << /XObject << /Fm 5 0 R >> "
      "/Pattern << /P 6 0 R >> >> >>\nendobj\n"
      "4 0 obj\n<< /Length 53 >>\nstream\n"
      "/Fm Do /Pattern cs /P scn 120 20 60 60 re f          \n"
      "endstream\nendobj\n"
      "5 0 obj\n<< /Type /XObject /Subtype /Form /BBox [0 0 200 200] "
      "/INKB_Overlay true /Resources << /Pattern << /P 6 0 R >> >> "
      "/Length 38 >>\nstream\n"
      "/Pattern cs /P scn 20 20 60 60 re f   \n"
      "endstream\nendobj\n"
      "6 0 obj\n<< /Type /Pattern /PatternType 1 /PaintType 1 /TilingType 1 "
      "/BBox [0 0 40 40] /XStep 40 /YStep 40 "
      "/Resources << /Font << /F1 7 0 R >> >> /Length 38 >>\nstream\n"
      "BT /F1 12 Tf 5 5 Td (AB) Tj ET        \n"
      "endstream\nendobj\n"
      "7 0 obj\n<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>\nendobj\n"
      "trailer\n<< /Root 1 0 R /Size 8 >>\n%%EOF\n";
  FPDF_DOCUMENT doc = Open((Bytes){(unsigned char*)kPdf, sizeof(kPdf) - 1});
  FS_RECTF tagged = {25, 75, 75, 25};
  FS_RECTF both = {10, 190, 190, 10};

  char* report = InspectEx(doc, &tagged, INK_INSPECT_COUNT_MARKED);
  EXPECT(Field(report, "patternContent") == 0);
  EXPECT(Field(report, "paths") == 0);
  // The two characters of the cell, and the path painted with it.
  EXPECT(Field(report, "markedPaths") == 3);
  INK_Inspect_Free(report);

  report = InspectEx(doc, &both, INK_INSPECT_COUNT_MARKED);
  EXPECT(Field(report, "patternContent") == 2);
  EXPECT(Field(report, "paths") == 1);
  EXPECT(Field(report, "markedPaths") == 3);
  INK_Inspect_Free(report);
  FPDF_CloseDocument(doc);
}

static void AddShape(FPDF_PAGE page,
                     FPDF_ANNOTATION_SUBTYPE subtype,
                     FS_RECTF rect,
                     int grey) {
  FPDF_ANNOTATION annot = FPDFPage_CreateAnnot(page, subtype);
  EXPECT(annot);
  EXPECT(FPDFAnnot_SetRect(annot, &rect));
  if (grey >= 0) {
    EXPECT(EPDFAnnot_SetColor(annot, FPDFANNOT_COLORTYPE_InteriorColor,
                              (unsigned)grey, (unsigned)grey, (unsigned)grey));
  }
  FPDFPage_CloseAnnot(annot);
}

// Shapes and ink over text are candidates with INK_INSPECT_WIDE_CANDIDATES
// only, and a shape filled near white never is.
static void FindsWideCandidates(Bytes file) {
  FPDF_DOCUMENT doc = Open(file);
  FPDF_PAGE page = FPDF_LoadPage(doc, 0);
  EXPECT(page);
  FS_RECTF whole = PageRect(page);
  AddShape(page, FPDF_ANNOT_CIRCLE, whole, 128);
  AddShape(page, FPDF_ANNOT_SQUARE, whole, 250);
  AddShape(page, FPDF_ANNOT_INK, whole, -1);
  // Not filled.
  AddShape(page, FPDF_ANNOT_SQUARE, whole, -1);
  FPDF_ClosePage(page);

  ExpectSameReport(doc, NULL);
  char* report = InspectEx(doc, NULL, 0);
  EXPECT(Occurrences(report, "\"kind\"") == 0);
  INK_Inspect_Free(report);

  report = InspectEx(doc, NULL, INK_INSPECT_WIDE_CANDIDATES);
  EXPECT(Occurrences(report, "\"kind\"") == 2);
  EXPECT(Occurrences(report, "\"annotation-shape\"") == 1);
  EXPECT(Occurrences(report, "\"annotation-ink\"") == 1);
  // What lies under one is counted.
  EXPECT(Field(report, "textChars") > 0);
  INK_Inspect_Free(report);

  // 245 is near white and 244 is not.
  page = FPDF_LoadPage(doc, 0);
  AddShape(page, FPDF_ANNOT_SQUARE, whole, 245);
  AddShape(page, FPDF_ANNOT_SQUARE, whole, 244);
  FPDF_ClosePage(page);
  report = InspectEx(doc, NULL, INK_INSPECT_WIDE_CANDIDATES);
  EXPECT(Occurrences(report, "\"annotation-shape\"") == 2);
  INK_Inspect_Free(report);
  FPDF_CloseDocument(doc);
}

static FPDF_DOCUMENT OpenText(const char* pdf) {
  return Open((Bytes){(unsigned char*)pdf, strlen(pdf)});
}

#define PDF_HEAD                                            \
  "%PDF-1.7\n"                                              \
  "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n"    \
  "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n" \
  "7 0 obj\n<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>\nendobj\n"
#define PDF_TAIL "trailer\n<< /Root 1 0 R /Size 9 >>\n%%EOF\n"

// A form tagged as an overlay that draws text and a mid-blue box over it. As
// a candidate it says what it holds itself, or the text would go unreported:
// the box is neither dark nor light enough to be a candidate of its own.
static void ReportsWhatAnOverlayHolds(void) {
  FPDF_DOCUMENT doc = OpenText(
      PDF_HEAD
      "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] "
      "/Contents 4 0 R /Resources << /XObject << /Fm 5 0 R >> "
      "/Font << /F1 7 0 R >> >> >>\nendobj\n"
      "4 0 obj\n<< /Length 52 >>\nstream\n"
      "BT /F1 12 Tf 30 50 Td (AB) Tj ET /Fm Do             \n"
      "endstream\nendobj\n"
      "5 0 obj\n<< /Type /XObject /Subtype /Form /BBox [0 0 200 200] "
      "/INKB_Overlay true /Resources << /Font << /F1 7 0 R >> >> "
      "/Length 76 >>\nstream\n"
      "BT /F1 12 Tf 30 50 Td (SECRET) Tj ET 0.2 0.4 0.8 rg 20 40 80 30 re f     \n"
      "endstream\nendobj\n" PDF_TAIL);
  ExpectSameReport(doc, NULL);
  char* report = InspectEx(doc, NULL, INK_INSPECT_WIDE_CANDIDATES);
  EXPECT(Occurrences(report, "\"kind\"") == 1);
  EXPECT(Occurrences(report, "\"overlay\"") == 1);
  EXPECT(Field(report, "textChars") == 2);
  EXPECT(Field(report, "markedTextChars") == 6);
  EXPECT(Field(report, "markedPaths") == 1);
  INK_Inspect_Free(report);
  FPDF_CloseDocument(doc);
}

// A stamp that moves a form into view, the form tagged as a copy of the page
// (and in |tags| perhaps as an overlay). With a flag the text counts where
// the stamp shows it.
static void ReadsAForgedPageCopy(const char* tags, const char* field) {
  char pdf[1600];
  snprintf(pdf, sizeof(pdf),
           "%s3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] "
           "/Annots [4 0 R] >>\nendobj\n"
           "4 0 obj\n<< /Type /Annot /Subtype /Stamp /Rect [0 0 200 200] "
           "/AP << /N 5 0 R >> >>\nendobj\n"
           "5 0 obj\n<< /Type /XObject /Subtype /Form /BBox [0 0 200 200] "
           "/Resources << /XObject << /Fm 6 0 R >> >> /Length 38 >>\nstream\n"
           "q 1 0 0 1 -500 -500 cm /Fm Do Q       \n"
           "endstream\nendobj\n"
           "6 0 obj\n<< /Type /XObject /Subtype /Form /BBox [500 500 700 700] "
           "%s /Resources << /Font << /F1 7 0 R >> >> /Length 38 >>\nstream\n"
           "BT /F1 12 Tf 530 550 Td (SECRET) Tj ET\n"
           "endstream\nendobj\n%s",
           PDF_HEAD, tags, PDF_TAIL);
  FPDF_DOCUMENT doc = OpenText(pdf);
  FS_RECTF shown = {20, 70, 120, 40};
  ExpectSameReport(doc, &shown);
  char* report = InspectEx(doc, &shown, INK_INSPECT_COUNT_MARKED);
  EXPECT(Field(report, field) == 6);
  INK_Inspect_Free(report);
  FPDF_CloseDocument(doc);
}

// An ink line that runs along an axis can have a /Rect with no height.
static void FindsAFlatInkLine(Bytes file) {
  FPDF_DOCUMENT doc = Open(file);
  FPDF_PAGE page = FPDF_LoadPage(doc, 0);
  AddShape(page, FPDF_ANNOT_INK, (FS_RECTF){10, 55, 100, 55}, -1);
  FPDF_ClosePage(page);
  char* report = InspectEx(doc, NULL, INK_INSPECT_WIDE_CANDIDATES);
  EXPECT(Occurrences(report, "\"annotation-ink\"") == 1);
  EXPECT(Field(report, "textChars") > 0);
  INK_Inspect_Free(report);
  FPDF_CloseDocument(doc);
}

int main(int argc, char** argv) {
  if (argc != 2) {
    fprintf(stderr, "usage: smoke-native <file.pdf>\n");
    return 1;
  }
  Bytes file = ReadFile(argv[1]);
  INK_Init();
  ReadsAFile(file);
  RedactsAPage(file);
  ImportsAPage(file);
  CountsMarkedContent(file);
  CountsMarkedPatterns();
  FindsWideCandidates(file);
  FindsAFlatInkLine(file);
  ReadsAForgedPageCopy("/INKB_PageCopy true", "annotationText");
  ReadsAForgedPageCopy("/INKB_PageCopy true /INKB_Overlay true",
                       "markedTextChars");
  ReportsWhatAnOverlayHolds();
  INK_Destroy();
  free(file.data);
  puts("smoke-native: ok");
  return 0;
}
