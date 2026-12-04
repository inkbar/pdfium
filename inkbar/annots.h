// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Edward Coleridge Smith
//
// Reports what a file says about a page's annotations and the order its
// structure tree gives them, and draws one annotation's appearance. Each
// report says what the file holds and decides nothing: which annotations a
// viewer lists, what a flag means or what a colour of five components is, is
// the caller's to decide.

#ifndef INKBAR_ANNOTS_H_
#define INKBAR_ANNOTS_H_

#include <stdint.h>

#include "public/fpdfview.h"

#ifdef __cplusplus
extern "C" {
#endif

// Each report is UTF-8 JSON in a malloc'd buffer freed with INK_Json_Free, or
// NULL when it could not be read (no document, no such page). Reports write at
// most 16 MB: an entry that would pass that is left out, the report stops
// there, and its "truncated" is true.
//
// Text = "the text" | { "bytes": "<hex>" }
// A text string of the file as text, or as its bytes in hex when they are
// neither UTF-16 with a byte order mark (an odd length or an unpaired surrogate
// is not), UTF-8 with one, nor PDFDocEncoding (0x7F, 0x9F and 0xAD are
// undefined there). Text is cut after the last character whose written form
// (UTF-8 with JSON escapes) ends within 1 MB, hex after 512 KB of bytes; an
// entry with a cut value has "truncated": true. A name is written as its
// bytes, each the code point of its value (U+0000 to U+00FF). An integer is
// written exactly as PDFium holds it (32 bits; an unsigned one past INT_MAX
// unsigned). A real is written as the shortest decimal that reads back as the
// 32-bit float PDFium keeps for it, fixed or scientific, whichever is
// shorter (0.4 as 0.4, 600.0 as 600, 1e20 as 1e+20); PDFium keeps no more of
// the token. A number that is absent where a number is due, not a number or
// not finite is null. A reference is [number, generation], the generation
// that of the object the file holds under the number, 0 when none.

// Reads /Annots from the page dictionary without parsing the page's content,
// so it loads no font: an appearance stream is read with PDFium's content
// tokenizer, which loads none either.
// { "tabs": "S", "annots": [ {
//     "index": 0, "subtype": "Text", "objectNumber": 12, "generation": 0,
//     "rect": [l, b, r, t] | null, "rectOk": true, "flags": 4,
//     "hasAppearance": true, "appearance": "stream" | "states" | null,
//     "states": ["Off", "Yes"], "as": "Off",
//     "quads": [...], "color": [...], "interiorColor": [...], "opacity": 0.5,
//     "contents": Text, "author": Text, "created": Text, "modified": Text,
//     "icon": "Comment", "inReplyTo": [7, 0], "intent": "FreeTextCallout",
//     "replyType": "Group", "rotate": 90,
//     "line": [x1, y1, x2, y2], "lineEndings": ["None", "OpenArrow"],
//     "vertices": [...], "inkLists": [[...], ...],
//     "borderStyle": { "width": 1, "style": "D", "dash": [3, 2] },
//     "border": [0, 0, 1], "borderDash": [4, 2],
//     "da": Text, "q": 1, "pmd": true, "parent": [9, 0],
//     "savedData": true, "popup": true, "popupRef": [14, 0],
//     "overlayText": Text, "callout": [x1, y1, x2, y2, x3, y3],
//     "fringe": [l, t, r, b], "lineEnding": "OpenArrow",
//     "defaultAppearanceFont": "Helvetica",
//     "appearanceText": { "fontSize": 12, "color": [0.5], "origin": [x, y],
//                         "font": "Helvetica", "fontEmbedded": true },
//     "appearanceStroke": { "color": [0.8, 0, 0], "mixed": true },
//     "appearanceAlpha": { "fill": [0.5], "stroke": [1] },
//     "appearanceBlend": ["Multiply"], "appearanceForms": true,
//     "defaultStyle": Text,
//     "textEscapes": ["Contents", "T"],
//     "richText": Text, "keys": ["Contents", "F", "Rect", "Subtype"],
//     "truncated": true } ],
//   "truncated": false }
// Each entry takes from the report's 16 MB as it is written (keys charged
// 1 KB, a number 16 bytes, text and names what they write), so objects the
// file shares between many annotations cannot grow one entry past the cap:
// an entry cut by it has "truncated": true and ends the report.
// "annots" has an entry for every dictionary in /Annots, in order, "index" its
// place there; any other entry, a stream included, is skipped and the entries
// after it keep their places. At most 200,000 entries. "objectNumber" and
// "generation" are absent for a direct dictionary. "rect", "rectOk",
// "hasAppearance", "appearance", "states", "as", "borderStyle", "border" and
// "borderDash" are described in report.h. "states" is in the byte order of
// the names, not the file's order: PDFium's parsed dictionary keeps none.
// "borderStyle"'s "dash" (/BS /D) and "borderDash" (/Border's fourth entry)
// are written as the file has them, an invalid dash included, up to
// 1,000,000 numbers each; a non-array is null. "flags" is /F. The other
// keys are present only when the file has the entry in the right type:
// "quads" /QuadPoints, "color" /C, "interiorColor" /IC, "line" /L and
// "vertices" /Vertices are arrays of numbers as written, any length;
// "inkLists" is /InkList, an array of arrays (an entry that is not an array
// is null). /QuadPoints, /Vertices and /InkList as a whole are read up to
// 1,000,000 numbers, and an entry cut there has "truncated": true.
// "opacity" is /CA; "contents" /Contents, "author" /T, "created"
// /CreationDate and "modified" /M are text strings.
// "icon" is /Name, "intent" /IT and "lineEndings" /LE names (an entry of /LE
// that is not a name is null). "inReplyTo" is /IRT when it is a reference;
// it may name the annotation itself. "da" is /DA and "q" /Q, the
// annotation's own, not inherited. "pmd" is true when /PMD is present.
// "parent" is /Parent when it is a reference. "replyType" is /RT, the reply
// type of an annotation with /IRT (R or Group in ISO 32000-2), when it is a
// name. "rotate" is the annotation's own /Rotate when it is a finite number,
// written as other numbers are; ISO 32000 defines no /Rotate on an
// annotation, but some editors write one. Another value leaves the key out,
// and "keys" still lists RT or Rotate. "tabs" is the page's /Tabs, a
// name, or null.
// "savedData" is true when the dictionary has the key /INKB_Gloss, whatever
// it holds (INK_Annot_SavedData gives its data only when it is a stream it
// can decode). "popup" is true when the dictionary has the key /Popup, whatever it
// holds, null included; "popupRef" is /Popup when it is a reference.
// "overlayText" is /OverlayText, a text string. "callout" is /CL and "fringe"
// /RD, arrays of numbers as written, any length (null for an entry that is
// not a number). "lineEnding" is /LE when it is a single name ("lineEndings"
// when it is an array). "defaultAppearanceFont" is the /BaseFont name of the
// font the annotation's own /DA names in its first Tf, or /AcroForm's /DA
// when the annotation has no /DA text string of its own, read as PDFium's
// CPDF_DefaultAppearance reads /DA: the font's entry in the annotation's own
// /DR /Font, else in /AcroForm /DR /Font, each step a dictionary and
// /BaseFont a name; absent when neither has it.
// "appearanceText" is given for a /FreeText with a normal appearance stream
// (/AP /N, or its state under /AS) that shows text: the first operator that
// would make PDFium add a text object once a Tf has set a font (Tj, ' and "
// with a string that is not empty, TJ with an array that holds one), in
// content order, the forms it paints with Do followed depth first (at most
// 64 deep, a form that paints itself stopped), each form's resources chosen
// as PDFium chooses them with the page's /Resources as the fallback. Only q
// and Q, cm, the text positioning operators (BT, Tm, Td, TD, T*, TL, Ts, Tz
// and the line moves of ' and "), Tf, the colour operators (g, rg, k, cs,
// sc, scn and G, RG, K, CS, SC, SCN) and the operators that build, paint
// and end a path are followed.
// "fontSize" is the Tf size times the vertical scale (the length of the
// transformed unit y vector) of the text matrix, then the CTM, then the
// /Matrix of each form, the appearance's own included, and of the CTM each
// was painted with. "color" is the fill colour in force there, its
// components as set (1, 3 or 4): [0] when none was set, the space's initial
// colour after cs, and for sc and scn their 1, 3 or 4 numbers, given only
// for a gray, RGB or CMYK space (device, calibrated or ICC based).
// "origin" is where that text starts, [x, y] in page user space. The text
// position is the one Td, TD, T*, ' and " leave, with the leading TL and TD
// set, raised by Ts, and moved by the numbers a TJ array holds ahead of its
// first string, scaled by Tz, as PDFium moves horizontal text. It goes
// through the text matrix, the CTM and the /Matrix of each form, the
// appearance's own included, and then through the matrix that fits the
// appearance's /BBox under its /Matrix onto /Rect (ISO 32000-1 12.5.5,
// algorithm 8.1), made with the CFX_Matrix::MatchRect() PDFium draws the
// annotation with. The page's /Rotate and the NoRotate flag play no part.
// Absent when /Rect or /BBox is not four finite numbers, when either box is
// less than 0.001 wide or high, and when the point is not finite.
// "font" is the /BaseFont name of the font resource the Tf in force names.
// It is looked up when the Tf is read, in the /Font resources of the stream
// that holds the Tf (a form's own, else its parent's, else the page's, as
// PDFium chooses them), so a form that shows text in the font its caller
// set reports the caller's font. Absent when the resources lack the font or
// it has no /BaseFont name, as a Type 3 font has none. "fontEmbedded" is
// true, and otherwise absent, when that font's /FontDescriptor, or for a
// Type 0 font that of its first descendant, holds a stream under /FontFile,
// /FontFile2 or /FontFile3. Neither key loads a font.
// A key is absent when the stream gives no answer (a size that is not
// finite, a colour in any other space or a pattern); the object is absent
// when the stream shows no text.
// "appearanceStroke" is given for a /FreeText whose normal appearance
// strokes a path. "color" is the stroke colour in force at the first S, s,
// B, B*, b or b* that has a path with a segment to stroke (re, or l, c, v
// or y after a start), in content order with forms followed as above. It is
// read as the fill colour is, from G, RG, K, CS, SC and SCN: [0] when none
// was set. "mixed" is true, and otherwise absent, when a later stroke is in
// a colour with other components or in one that cannot be given; [0] and
// [0, 0, 0] differ. Absent when nothing is stroked and when the first
// stroke's colour is in a space that is not gray, RGB or CMYK. Text in a
// stroking rendering mode is not a stroke, and line width, clipping and
// opacity are not judged.
// The whole appearance is read for the two keys, the content after the
// first text included. Each stream is read once a report, and nothing is
// kept on the document. An inline image is stepped over by its bytes, to an
// EI between white space, its colour space not looked up. The walk is
// bounded: a report spends at most 16 Mi units reading appearances (one a
// token, 1,024 a form stream read, one each 64 bytes stored, 4 each
// resource dictionary looked for and each entry read from one, see below)
// and decodes at most 64 MB from them; one appearance or form stream is
// stored in at most 2 MB and decodes to at most 1 MB, with no filter or one
// FlateDecode (a PNG predictor undone), checked before it is decoded and
// with the inflate stopped at the cap; and one appearance holds at most
// 1,024 states saved by q at once, its forms' included. A walk that meets a
// stream past those caps or with another filter, or passes either limit,
// gives no "appearanceText" and no "appearanceStroke", and once the
// report's units or bytes are spent no free text after it does; both keys
// are optional, so this is not "truncated".
// "appearanceAlpha" and "appearanceBlend" are read when /AP /N is a stream
// (an appearance of one state), for any subtype: from the /ExtGState of
// that stream's own /Resources and of the own /Resources of every form
// XObject its content paints with Do, to any depth, each entry resolved
// when it is a reference. A form is looked up as it is drawn, in the
// stream's /Resources /XObject, else its parent's, else the page's. Every
// entry of those dictionaries counts, whether or not the content uses it
// with gs. No font is loaded.
// "appearanceAlpha" gives the distinct /ca ("fill") and /CA ("stroke")
// numbers, finite ones only, each list in ascending order (one of them may
// be empty). A real too large for a float reads as infinity and is left
// out. "appearanceBlend" gives the distinct /BM names (an array gives its
// first entry when that is a name), in byte order; a name with no
// characters is left out. Each is absent when no entry sets it. At most 64
// /ExtGState entries are read for one annotation, over its appearance and
// all the forms it paints, each dictionary's in the byte order of their
// names, and 16 values kept in each list; past either the entry has
// "truncated": true.
// The forms are found by reading content with the tokenizer and caps of the
// walk above. For a free text the one walk gives its style and these facts.
// For any other annotation only Do and inline images are followed, a
// stream's content is read only when one of the first 64 entries of its
// XObject resources is a form or there are more than 64, and a form is
// entered once, however often it is painted. The /ExtGState of a form is
// read once for an annotation in either case. The read is charged to the
// report's 16 Mi units: 4 for each /ExtGState and each XObject dictionary
// looked for, found or not, and 4 for each entry read from one, beside the
// cost of the streams read. An appearance or a form
// that cannot be read within the caps, a form nested more than 64 deep, and
// units that run out give the entry "truncated": true, as the facts may
// then be incomplete; once the report's units are spent every later
// appearance gives none and says so.
// "appearanceForms" is true when that same stream's own content paints a
// form XObject with Do (a stream with /Subtype /Form; an image does not
// count). The graphics states of the forms are in "appearanceAlpha" and
// "appearanceBlend", so the key says only that the appearance is built
// from forms. Absent when the stream paints no form, and when its content
// could not be read (the entry then has "truncated": true).
// "defaultStyle" is /DS, the default style string, as Text when it is a text
// string; another type leaves it out and "keys" still lists DS.
// "textEscapes" names the annotation's own text strings among /Contents, /T,
// /Subj, /RC and /DS (in that order) whose bytes hold a language escape (ISO
// 32000-2 7.9.2.2): in UTF-16 with a byte order mark the code unit U+001B,
// in UTF-8 with one or in PDFDocEncoding the byte 0x1B. The code itself is
// not read. The report's Text has the escapes taken out of UTF-16 and
// UTF-8 text (PDFium's decoding), so this is how a caller knows that
// writing the text back would drop them. PDFium leaves PDFDocEncoding text
// as it is, where the byte 0x1B reads as U+02D9, and the key still names
// the string. Absent when no such string holds one.
// "keys" is given for every entry: the names of the dictionary's own keys
// (not those of /AP or any dictionary inside it), written as other names
// are, in byte order (PDFium's parser keeps a dictionary sorted by key, a key
// written twice once), at most 256; past that the entry has "truncated":
// true. A key is listed whatever it holds, null included.
// "richText" is /RC: a text string as Text; or a stream decoded whole within
// 1 MB (no filter, or one FlateDecode with a PNG predictor undone, through
// the bounded decode INK_Annot_SavedData uses, the inflate stopped at the
// cap), its bytes then read as a text string's. A stream that does not
// decode within 1 MB, or with another filter, gives no "richText"; "keys"
// still lists RC. A report reads at most 64 MB of /RC streams, each charged
// its stored bytes (at most 2 MB) and what it decoded to (1 MB when it did
// not): once less than 3 MB is left, a later stream is not read and its
// entry has "truncated": true. Never writes to the document.
char* INK_Annots_Page(FPDF_DOCUMENT doc, int page_index);

// The saved data of an annotation Inkbar wrote: its /INKB_Gloss stream,
// decoded, when that is a stream of at most 8 MB (8,388,608 bytes) decoded.
// |object_number| and |generation| must name an entry of the page's /Annots
// written as a reference, the generation that of the object the file holds,
// as "objectNumber" and "generation" give them. Returns a malloc'd buffer
// freed with INK_Json_Free and sets |*out_size| to its length; returns NULL
// and leaves |*out_size| as it was when there is no such annotation or page,
// |out_size| is NULL, the entry is not a stream, it cannot be decoded or it
// is larger. A stream with no filter gives its stored bytes; one FlateDecode
// is inflated to the end of its zlib stream, and a PNG predictor
// /DecodeParms asks for is undone; any other filter, a chain of filters and a
// TIFF predictor cannot be decoded. Inflating stops at 8 MB and never holds
// more. In an encrypted file the stream is decrypted first. The bytes are
// not checked as text. Never writes to the document.
uint8_t* INK_Annot_SavedData(FPDF_DOCUMENT doc,
                             int page_index,
                             int object_number,
                             int generation,
                             int* out_size);

// { "order": [12, 15, 13], "truncated": false }
// The object numbers of page |page_index|'s annotations in the order the
// structure tree (/StructTreeRoot /K) reaches them: depth first through /K,
// each object reference (/Type /OBJR) whose /Obj is a reference to an
// annotation in the page's /Annots, each annotation once. Annotations the tree
// does not reach are not listed. The walk visits each object once, goes at
// most 1,000 levels deep and reads at most 1,000,000 objects; "truncated" is
// true when either cap cut it short. A file with no structure tree gives
// "order": [].
char* INK_Struct_Order(FPDF_DOCUMENT doc, int page_index);

// Draws the normal appearance of the annotation at place |annot_index| of the
// page's /Annots into |bitmap|, as EPDF_RenderAnnotBitmap draws it: |matrix|
// (a, b, c, d, e, f; NULL for none) is applied after the page's display
// matrix, so [sx 0 0 sy 0 0] puts the page's top left at the bitmap's origin,
// sx being the bitmap's width over the page's display width and sy likewise.
// |state| is a state of /AP /N to draw whatever /AS says, as its name's bytes
// with a NUL (the report's code points U+0000 to U+00FF are those bytes);
// NULL or "" draws the state /AS selects. A state /N lacks, or /N that is a
// stream with a state given, draws nothing. Nothing is written to the
// document: a widget with no appearance is drawn from memory or not at all.
// Returns 1 when it drew, 0 otherwise: a NULL bitmap or page, no dictionary
// at |annot_index|, an annotation with no rectangle to draw in, a page an
// InkRender holds (INK_Render_Start to INK_Render_Close), and always for a
// hidden annotation (/F Hidden) and for a popup, open or closed: PDFium would
// write an appearance into the file for an open popup that has none.
int INK_Annot_Draw(FPDF_BITMAP bitmap,
                   FPDF_PAGE page,
                   int annot_index,
                   const char* state,
                   const float* matrix);

#ifdef __cplusplus
}  // extern "C"
#endif

#endif  // INKBAR_ANNOTS_H_
