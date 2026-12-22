// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Edward Coleridge Smith
//
// Reports what a file says about a page's annotations and links, its outline
// and its named destinations. Each call reports facts and decides nothing:
// byte strings from the file are hex ("...Hex"), unchanged, and a JavaScript
// action's source is text that nothing runs.

#ifndef INKBAR_LINKS_H_
#define INKBAR_LINKS_H_

#include "public/fpdfview.h"

#ifdef __cplusplus
extern "C" {
#endif

// Each call returns UTF-8 JSON in a malloc'd buffer freed with INK_Json_Free,
// or NULL when it could not read (no such page, no document). Only the first
// action of a chain is read.
//
// INK_Links_Page and INK_Outline each write at most 16 MB (report.h's
// kMaxReportBytes). An entry is charged the bytes it writes; one the report
// cannot take is left out, the list ends there and the report says
// "truncated". What can be long is charged before it is written: a hex
// string twice its bytes, a name its bytes, /QuadPoints 16 a number, text
// as report.h's AppendDecodedText charges it. So an entry the report cannot
// take writes none of the string, name or array that was too much, however
// long the object is (one inside an object stream can be far longer than
// the file). PDFium still parses an object the report reads, which holds it
// in memory whole.
//
// A destination's page is looked up in a table of the page tree that is
// made once a document (PageFinder below), not by PDFium, whose lookup reads
// its page list and then the whole tree for an object that is no page. The
// walk that makes the table reads at most 4,194,304 nodes and entries; a
// page it did not reach is -1 and the report says "truncated"; its lists go
// on.
//
// Dest   = { "page": 3, "pageRef": [12, 0] | null, "fit": "XYZ",
//            "args": [72, 700, null, null], "argCount": 3,
//            "argKinds": ["number", "number", "null"], "argIndirect": false,
//            "fitKind": "name", "pageKind": "ref" }
//        | { "nameHex": "636861707465722d32" }
// "page" is the index of the page the first entry names, or -1 when it names no
// page of this file: a page dictionary not in the page tree, a number that is
// negative or not less than the page count, anything else. A remote go-to's or
// a launch's "dest" names a page of another file, so there a number is given as
// the file has it. "pageRef" is the object number and generation the first
// entry refers to, or null when it is not a reference; the generation is that
// of the object the file holds under the number (PDFium keeps none in a
// reference), 0 when there is none. "fit" is one of XYZ, Fit, FitH, FitV, FitR,
// FitB, FitBH, FitBV, else "Unknown". "args" are the four entries after the fit
// name, each a number or null (absent, null or not a number). A string or name
// is a named destination, not looked up. Anything else is null.
// The last five keys give the array's shape as the file wrote it, so a caller
// can check it as PDF.js does. "argCount" is the number of entries after the
// fit, any number. "argKinds" has one entry for each of the first 8 of them,
// each resolved: "number", "null" (a null object, or a reference to no
// object) or "other". "argIndirect" says whether any of those 8 is written as
// a reference, which PDF.js does not resolve. "fitKind" is "name", "string" or
// "other" for the second entry as written, "missing" when there is none.
// "pageKind" is "ref" for a reference to a dictionary, "integer" for a whole
// number, else "other", and "missing" for an empty array; with "pageRef", a
// reference to anything else can be told apart. Only the first 10 entries are
// read.
//
// Action = { "s": "URI", "uriHex": "...", "uriKind": "string" | "name" | null }
//        | { "s": "GoTo", "dest": Dest | null }
//        | { "s": "GoToR" | "Launch", "fileHex": "..." | null,
//            "fileKind": "string" | "spec" | null, "dest": Dest | null,
//            "newWindow": true | false | null }
//        | { "s": "Named", "name": "NextPage" }
//        | { "s": "JavaScript", "js": "app.launchURL('...')",
//            "scriptTruncated": true }
//        | { "s": "<any other /S>" }
// "uriHex" is /URI's bytes, a string's or a name's; "uriKind" says which, and
// is null, with "uriHex" empty, when /URI is neither. "fileHex" is /F when it
// is a string, else the first string of a file specification's /UF, /F, /Unix,
// /Mac and /DOS; "fileKind" says whether /F was a string or a file
// specification, null when it was neither. "js" is /JS decoded as PDFium
// decodes it, from a string or a stream, and cut after the last character
// whose written form, as UTF-8 with JSON escapes (6 bytes for a control
// character, 2 for a quote or a backslash), ends within 4,096 bytes. On one
// page the scripts of all its links write at most 1,048,576 such bytes in
// all; once that is spent, each later script is written empty.
// "scriptTruncated" is present, and true, only when a script was cut. A
// name's bytes above 0x7F are written as the code points U+0080 to U+00FF.
// Only the start of /JS is read. Of a string, at most twice the bytes the
// script may write and 4 more, ending between characters and outside a
// language escape (report.h's AppendDecodedText): a longer string is cut
// there, and says so even when language escapes left it less text than the
// cap. A string that language escapes make shorter than a quarter of the
// bytes read is charged that quarter. A stream is read as the form report
// reads a /JS stream (report.h's ScriptReader): once a report however many
// actions share it, at most its first 16 MB, within the 64 MB a report may
// read and decode from streams; a Flate stream, alone or after ASCII85 and
// ASCIIHex filters, is inflated to the cap whatever its length, and any
// other filter chain is not read at all when it could give more than the
// allowance has left from the bytes stored. A stream cut or not read says
// "scriptTruncated", and one not read is written empty. The reader keeps
// 16 MB of decoded text a report (4 bytes a character, at most 4 MB written
// of each stream), which a page's stream scripts share: past it a stream is
// not read. Bytes that give no text count like language escapes: a string
// that opens with 8,196 bytes that are not valid UTF-8 after a UTF-8 byte
// order mark is written empty and says "scriptTruncated".

// Reads /Annots from the page dictionary without parsing the page's content.
// { "annots": [ { "index": 0, "subtype": "Link", "flags": 4, "obj": 12,
//                 "generation": 0, "rectOk": true, "hasQuads": false,
//                 "quadsOk": true } ],
//   "links":  [ { "index": 0, "rect": [l,b,r,t], "quads": [x1,y1,...] | null,
//                 "dest": Dest | null, "destInvalid": true,
//                 "action": Action | null, "aa": Action | null } ],
//   "truncated": true }
// "truncated" is present, and true, only when the report's 16 MB ended the
// lists (both end at the same annotation, and the ones after it are in
// neither) or a destination's page was not looked up. Reading /QuadPoints is
// charged one byte a number for every annotation, and writing a link's 16 a
// number, so an array that many annotations share ends the lists the same
// way, and so does a link's array of more than 1,000,000 numbers (in
// practice about 986,000, what 16 MB take at 17 a number).
// "annots" has an entry for every dictionary in /Annots, "index" its place
// there; any other entry, a stream included, is skipped. "obj" is 0 for a
// direct object, and so is "generation". "rectOk": /Rect is 4 finite numbers.
// "hasQuads": /QuadPoints is present and not null, whatever it holds.
// "quadsOk": /QuadPoints is absent, or a non-empty array of finite numbers
// whose length is a multiple of 8. "links" has the Link annotations: "rect"
// normalised, [0,0,0,0] when /Rect is not well formed; "quads" null when
// /QuadPoints is absent or not well formed. "destInvalid" is present, and true,
// only when /Dest is in the dictionary (null included) but is not a string, a
// name or an array; "dest" is then null. It covers nothing else: an array that
// is no valid explicit destination (a bad page entry, a wrong number of
// arguments) is reported as "dest", and a caller applies the checks for an
// explicit destination to "dest" itself. "action" is null when /A is absent
// or not a dictionary. "aa" is /AA's /D, else its /U.
char* INK_Links_Page(FPDF_DOCUMENT doc, int page_index);

// { "items": [ { "depth": 0, "title": "Cover", "flags": 2, "count": -2,
//                "dest": Dest | null, "action": Action | null } ],
//   "truncated": false }
// Depth first. "flags" is /F (1 italic, 2 bold), "count" /Count. Stops at
// depth 64 (depths 0 to 63) and at 100,000 items, and never visits an object
// twice; "truncated" is true when any of the three cut it short, when the
// report's 16 MB ended the list, when a title was cut, and when a
// destination's page was not looked up.
// "title" is /Title as PDFium decodes it, cut after the last character that
// ends within 1 MB (1,048,576 written bytes). Of a string or a name at most
// the first 2 MB + 4 bytes are read, as AppendDecodedText reads them, and a
// title that language escapes make shorter than a quarter of the bytes read
// is charged that quarter; a stream is read as a /JS stream is, and is
// written empty when it is not read. An item's "js" is not counted against
// any page's scripts.
char* INK_Outline(FPDF_DOCUMENT doc);

// |name|: |len| bytes as the file has them. Looks in /Names /Dests, then the
// catalog's /Dests, and returns an explicit Dest, or "null" when the name is
// unknown, and for a NULL |name| or a |len| of 0 or less.
char* INK_Dest_Named(FPDF_DOCUMENT doc, const unsigned char* name, int len);

// Frees JSON from the calls above. NULL is a no-op.
void INK_Json_Free(char* json);

#ifdef __cplusplus
}  // extern "C"
#endif

// For Inkbar's own sources; inkbar.h leaves it out.
#if defined(__cplusplus) && !defined(INKBAR_INKBAR_H_)

#include <stdint.h>

#include <map>
#include <string>

class CPDF_Array;
class CPDF_Document;
class CPDF_Object;

namespace inkbar::links {

// The most /Kids entries the one walk of a document's page tree reads. A
// tree of the most pages PDFium takes (1,048,575) has few more than that.
constexpr uint64_t kMaxPageWalk = 4194304;

// Finds the page an explicit destination names, from a table of the
// document's page tree that is made on the first lookup, in one walk of the
// tree, and kept until the document is closed. The module has no call that
// changes a page tree.
//
// A viewer shows pages by the index it gives FPDF_LoadPage, so the table
// gives each object the first index at which FPDF_LoadPage serves it, when
// the pages are loaded in order: the walk is CPDF_Document's
// TraversePDFPages(). It goes down the tree's /Kids in order and reads no
// /Count. A dictionary with no /Kids entry is a page, whatever its /Type,
// and takes the next index. An entry of /Kids that is no dictionary takes
// an index and serves no page. A node listed in its own /Kids is passed
// over there, and a node whose /Kids is no array takes no index. Nothing is
// remembered as visited: a page or a node listed twice is served twice, and
// has its first index. The walk ends at a node 1,024 levels down, as PDFium
// serves no further page after one. A root with no /Kids array is the one
// page when it is a page. An index that is not below the page count (the
// root's /Count when that is from 1 to 1,048,574, else the pages PDFium
// counts) is never served. An object that is never served, a page tree node
// among them, is -1.
//
// On a tree whose /Count entries match its pages this is the index
// CPDF_Document::GetPageIndex() gives. On one where they do not, that call
// gives other answers: it trusts each /Count to pass over nodes, and it
// writes what it finds into the list FPDF_LoadPage serves pages from, so
// its answers, and the pages served, depend on the lookups made before in
// the same document. The reports make no such call. A destination whose
// page is a direct dictionary is -1 here, where that call gives the first
// page not loaded yet. Two shapes are not mirrored: in a linearized file
// PDFium serves the first page from the file's header, not the tree, and a
// node with /Type /Page whose /Kids is no array, last in the tree, is
// served the second time its index is asked for.
//
// The walk reads at most kMaxPageWalk entries. When it stops there, an
// object it found has its index, and one it did not is -1 and sets |*cut|:
// the report says "truncated".
class PageFinder {
 public:
  explicit PageFinder(CPDF_Document* doc) : doc_(doc) {}
  PageFinder(const PageFinder&) = delete;
  PageFinder& operator=(const PageFinder&) = delete;

  CPDF_Document* doc() const { return doc_; }
  // What CPDF_Dest::GetDestPageIndex() gives |dest|, with the page looked
  // up in the table.
  int IndexOf(const CPDF_Array* dest, bool* cut);

 private:
  CPDF_Document* const doc_;
};

// Writes |dest| as the Dest above for an explicit destination of this file
// (a page that is not a page of the document is -1, and so is one the walk
// of the page tree did not reach, which sets |*cut|), or null when it is not
// an array.
void AppendLocalDest(std::string* out,
                     PageFinder* pages,
                     const CPDF_Object* dest,
                     bool* cut);

}  // namespace inkbar::links
#endif

#endif  // INKBAR_LINKS_H_
