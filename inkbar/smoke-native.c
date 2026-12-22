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
  INK_Destroy();
  free(file.data);
  puts("smoke-native: ok");
  return 0;
}
