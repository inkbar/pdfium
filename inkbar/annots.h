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
//     "appearanceStroke": { "color": [0.8, 0, 0], "rect": true,
//                           "mixed": true },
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
// /BaseFont a name; absent when neither has it. A /DA longer than 4,096
// bytes is not read: it gives no font and the entry has "truncated": true.
// /AcroForm's /DA is read once a report.
// "appearanceText" is given for a /FreeText with a normal appearance stream
// (/AP /N, or its state under /AS) that shows text: the first operator that
// would make PDFium add a text object once a font is set (Tj, ' and " with
// a string that is not empty, TJ with an array that holds one), in content
// order, the forms it paints with Do followed depth first, each form's
// resources chosen as PDFium chooses them with the page's /Resources as the
// fallback. The page's are those CPDF_Page finds: the first level, from the
// page up its /Parent chain, that has a /Resources of any kind gives them,
// and they are none when that is no dictionary. Forms are followed as deep
// as PDFium draws them: 40 under the
// appearance. PDFium leaves a deeper form empty, so it is not read, the
// content after it is, and the entry has "truncated": true as another
// reader may draw it. A form that paints itself is entered again, as
// PDFium enters it, until that depth, so the first text is the innermost
// copy's and the entry has "truncated": true.
// The content is read as PDFium's content parser reads it. Only q and Q,
// cm, the text positioning operators (BT, Tm, Td, TD, T*, TL, Ts, Tz and
// the line moves of ' and "), Tf, Tr, gs (for the /Font and the /LC of the
// state it names, its keys told by their first four bytes and applied in
// order as PDFium applies them, so /Fontx sets the font too), J, the colour
// operators (g, rg, k, cs, sc, scn and G,
// RG, K, CS, SC, SCN), the operators that build, paint and end a path, Do
// and BI are followed. An operand PDFium reads as a string (the name Do,
// Tf, gs, cs and CS take) may be a name or a string, and a form's /Subtype
// may be either. Operands are counted as PDFium counts them: rg and RG do
// nothing without exactly three, k and K without exactly four, Tz without
// exactly one, m and l without exactly two; g and G take the last one; J
// takes the whole part of its number; sc
// and SC take the last four at most, scn and SCN all of them, and do
// nothing when the space has more components than that. Straight after an
// m PDFium reads numbers and path operators without counting, up to the
// first token that is neither, and so does the walk.
// "fontSize" is the Tf size times the vertical scale (the length of the
// transformed unit y vector) of the text matrix, then the CTM, then the
// /Matrix of each form, the appearance's own included, and of the CTM each
// was painted with. "color" is the fill colour in force there, given when
// the text rendering mode Tr set fills (0, 2, 4 or 6; Tr takes the whole
// part of its number and a mode from 0 to 7). Text in a mode that only
// strokes, or paints nothing (3 and 7), is still the first text, as PDFium
// adds a text object for it, and has no "color". The colour is given by its
// components as set (1, 3 or 4): [0] when none was set, and for sc and scn
// their numbers, given only for a gray, RGB or CMYK space (device,
// calibrated or ICC based), and only when every component is finite. cs
// and CS change the space and not the colour: PDFium paints in the colour
// there was until an operator sets one, and that colour is given. The
// pattern space is the exception: PDFium starts it with no pattern and
// paints nothing, so no colour is given. A cs or CS that names a space the
// resources lack,
// or one PDFium cannot load (a calibrated space with no usable white
// point), leaves the space as it was too. PDFium tells the family of a
// colour space by the first four bytes of its name, and so does the walk.
// "origin" is where that text starts, [x, y] in page user space. The text
// position is the one Td, TD, T*, ' and " leave, with the leading TL and TD
// set, raised by Ts, and moved by the numbers a TJ array holds ahead of its
// first string, as PDFium moves it: across, scaled by Tz, or down the page
// for a font that writes that way. Only a Type 0 font can: one whose
// /Encoding is a name does when the name ends in V. One whose /Encoding is
// a stream says so inside the stream, which is not read, so when such
// numbers move the first text there is no "origin" and the entry has
// "truncated": true. It goes
// through the text matrix, the CTM and the /Matrix of each form, the
// appearance's own included, and then through the matrix that fits the
// appearance's /BBox under its /Matrix onto /Rect (ISO 32000-1 12.5.5,
// algorithm 8.1), made with the CFX_Matrix::MatchRect() PDFium draws the
// annotation with. The page's /Rotate and the NoRotate flag play no part.
// Absent when /Rect or /BBox is not four finite numbers, when either box is
// less than 0.001 wide or high, and when the point is not finite.
// "font" is the /BaseFont name of the font resource the Tf in force names,
// or the /Font of a graphics state gs set after it. It is looked up when
// the operator is read, in the /Font resources of the stream that holds it
// (a form's own, else its parent's, else the page's, as PDFium chooses
// them), so a form that shows text in the font its caller set reports the
// caller's font. Absent when the resources lack the font or it has no
// /BaseFont name, as a Type 3 font has none. PDFium shows text in a stock
// font when the resources hold no dictionary under the name, so the text
// still counts. A font PDFium does not load is not the font in force. Only
// a Type 0 font can fail to load, and the dictionary tells: it needs
// exactly one descendant that is a dictionary and an /Encoding that is a
// name or a stream. After a Tf that names one that fails, the font there
// was stays, or none; after a graphics state that names one, there is no
// font, and text shows nothing until a Tf sets one. "fontEmbedded" is true, and
// otherwise absent, when that font's /FontDescriptor, or for a Type 0 font
// that of its first descendant, holds a stream under /FontFile, /FontFile2
// or /FontFile3. Neither key loads a font.
// A key is absent when the stream gives no answer (a size that is not
// finite, a colour in any other space or a pattern); the object is absent
// when the stream shows no text.
// "appearanceStroke" is given for a /FreeText whose normal appearance
// strokes a path. "color" is the stroke colour in force at the first S, s,
// B, B*, b or b* for which PDFium adds a path object, in content order with
// forms followed as above: the path has two points or more, or is one point
// closed onto itself under a round line cap (J, or the /LC of a graphics
// state) with no clip pending. It is read as the fill colour is, from G,
// RG, K, CS, SC and SCN: [0] when none was set. "rect" is true, and
// otherwise absent, when that first stroked path, as PDFium builds it, is
// one closed rectangle and nothing else: one re, or one subpath of four
// straight sides closed by h or by the operator (s, b, b*), whose sides
// lie along the axes, within a thousandth of the larger side, once the
// matrix in force (the appearance's /Matrix, each form's and every cm) is
// applied, and which has some width and height. A box turned a quarter is
// one; a box and anything more in the same path, an open outline, a curve
// and a slanted box are not. Where the rectangle lies against /Rect is not
// judged. A stroke that is an underline or a leader line has no "rect".
// "mixed" is true, and
// otherwise absent, when a later stroke is in a colour with other
// components or in one that cannot be given; [0] and [0, 0, 0] differ.
// Absent when nothing is stroked and when the first stroke's colour is in a
// space that is not gray, RGB or CMYK, or has a component that is not
// finite. Text in a stroking rendering mode is
// not a stroke, and line width, clipping and opacity are not judged.
// The whole appearance is read for the two keys, the content after the
// first text included. A stream is read once a report for the free texts
// that use it and once for the other annotations that do, and nothing is
// kept on the document. An inline image is stepped over as PDFium steps
// over it. When a keyword other than ID follows the BI ahead of any data,
// there is no image and the content carries on just after the BI.
// Otherwise the data is sized from the image dictionary (width, height,
// bits and the components of the colour space) and the image ends at the
// next EI keyword after it, read as a token, so an EI inside the data ends
// nothing. The colour space is a device one, or a name the resources hold:
// a name there, a calibrated gray, a calibrated RGB or a Lab space, or an
// entry PDFium cannot load as a colour space at all (an object that is no
// array, an empty array, a family it does not know), which it counts as
// three components. A name the resources lack is one component of one bit.
// An image with a /Filter (/F), with a colour space written as an array, or
// naming a resource of any other kind (ICC based, indexed, separation and
// the like) would have to be decoded or its colour space loaded to be
// sized. The walk stops there. An image is charged 16 units and one for
// each 64 bytes of it. To learn whether an image follows a BI the walk
// reads ahead to the first keyword, as PDFium does, and comes back when
// none does. A report reads at most 4 MB ahead that way, counted before
// each BI and after each element, and a walk that meets a BI once they are
// spent stops. The walk does not read the cell of a tiling pattern, the
// glyph procedures of a Type 3 font or the group of a soft mask. When scn
// or SCN names a pattern that is a stream, when text is shown in a Type 3
// font, and when a graphics state read or set has an /SMask that is a
// dictionary or a /Font that names a Type 3 font, the entry has
// "truncated": true, as what those draw is not in the facts. For an
// annotation that is no free text the same holds, with a Tf that names a
// Type 3 font in place of text shown in one. The walk is
// bounded: a report spends at most 16 Mi units reading appearances (one a
// token, 1,024 a form stream read, one each 64 bytes stored, 4 each
// resource dictionary looked for and each entry read from one, see below)
// and decodes at most 64 MB from them, a stream that does not decode within
// its cap counted as the whole cap; one appearance or form stream is
// stored in at most 2 MB and decodes to at most 1 MB, with no filter or one
// FlateDecode (a PNG predictor undone), checked before it is decoded and
// with the inflate stopped at the cap; and one appearance holds at most
// 1,024 states saved by q at once, its forms' included. A walk that meets a
// stream past those caps or with another filter, an inline image it cannot
// size, or passes either limit, stops: it gives no "appearanceText" and no
// "appearanceStroke", and once the report's units or bytes are spent no
// free text after it does. Whenever the walk of a free text stops before
// the end of its appearance, or leaves out a form deeper than PDFium
// draws, the entry has "truncated": true, whether /AP /N is a stream or a
// dictionary of states: PDFium may draw text or a stroke the report does
// not give.
// "appearanceAlpha" and "appearanceBlend" are read when /AP /N is a stream
// (an appearance of one state), for any subtype: from the /ExtGState of the
// resources that stream is drawn with and of those every form XObject its
// content paints with Do is drawn with, to the depth PDFium draws, each
// entry resolved when it is a reference. A form is looked up as it is
// drawn, in the stream's /Resources /XObject, else its parent's, else the
// page's. Every entry of the /ExtGState in the appearance stream's own
// /Resources counts, whether or not the content uses it with gs. Of the
// entries of a form the appearance paints, those count that the form's
// content, or that of a form drawn with the same resources, names with gs,
// found as PDFium finds them, and no others: a state a painted form holds
// and never sets changes nothing drawn. PDFium looks a gs name up in the
// page's /ExtGState when the resources in force have none, or are the
// page's: of the page's entries too those the content names with gs count,
// and no others. No font is loaded.
// A blend mode other than Normal and Compatible that is set inside an
// isolated or knockout transparency group does not blend with what is
// under the annotation. When the appearance stream, or a form it paints,
// has a /Group whose /S is Transparency and whose /I or /K is true (or a
// number that is not 0, as PDFium reads /I), and such a blend mode counts
// from its own content or from a form painted under it, the entry has
// "truncated": true; the mode is still listed. So has an entry where a
// form read before is painted again inside such a group and any such mode
// is listed. A blend set before the group is painted blends the whole
// group and does not cut the entry.
// "appearanceAlpha" gives the distinct /ca ("fill") and /CA ("stroke")
// values, each list in ascending order (one of them may be empty). A
// number is given as written. A value that is not a number is 0, as PDFium
// reads it, and a real too large for a float, which reads as infinity, is
// the 1 or the 0 PDFium clamps it to. "appearanceBlend" gives the distinct
// /BM values, each a name or a string, or the first entry of an array, in
// byte order; one with no characters is left out. Each is absent when no
// entry sets it. At most 64 /ExtGState entries are read for one
// annotation, over its appearance and all the forms it paints, each
// dictionary's in the byte order of their names, and 16 values kept in
// each list; past either the entry has "truncated": true.
// The forms are found by reading content with the tokenizer and caps of the
// walk above. For a free text the one walk gives its style and these facts.
// For any other annotation only Do, gs and inline images are followed, a
// stream's content is read only when one of the first 64 entries of its
// XObject resources is a form, there are more than 64, a gs in it would
// name a page entry or a painted form's, or its /Pattern resources hold a
// stream or its /Font
// resources a Type 3 font among their first 64 entries, and a form is
// entered once for the resources it is
// drawn with (its own, or with none those of each stream that paints it),
// however often it is painted. An /ExtGState dictionary is read once for
// an annotation in either case. The read is charged to the report's 16 Mi
// units: 4 for each /ExtGState, XObject, /Pattern and /Font dictionary
// looked for, found or not, 4 for each entry read from one and one for each
// key of a graphics state, beside the cost of the streams read. An
// appearance or a form that cannot be read within the
// caps, an inline image that cannot be stepped over, a form nested more
// than 40 deep, and units that run out give the entry "truncated": true,
// as the facts may then be incomplete; once the report's units are spent
// every later appearance gives none and says so.
// "appearanceForms" is true when that same stream's own content paints a
// form XObject with Do (a stream whose /Subtype is Form; an image does not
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
// the string. Absent when no such string holds one. The first 1 MB of a
// string is scanned, as much as the report writes of any text, and a report
// scans at most 64 MB over all its annotations. A longer string with no
// escape in its first 1 MB, and a string met once the 64 MB are spent, give
// the entry "truncated": true, as an escape may have gone unseen.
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
