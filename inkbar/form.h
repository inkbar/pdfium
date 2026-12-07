// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Edward Coleridge Smith
//
// Reports what a file says about its form, its JavaScript and itself. Each
// report says what the file holds and decides nothing; a script is its
// source as text, and nothing runs it.

#ifndef INKBAR_FORM_H_
#define INKBAR_FORM_H_

#include "public/fpdfview.h"

#ifdef __cplusplus
extern "C" {
#endif

// Each report is UTF-8 JSON in a malloc'd buffer freed with INK_Json_Free, or
// NULL when there is no document. Text, names, numbers, references and the
// 16 MB cap are as annots.h describes them.
//
// Scripts = { "K": ["source", ...], "A": [...], ... }
// Reading them has a work allowance of 4,000,000 reads a report (an action, a
// /Next array entry, an /AA key, a /Parent level), and each chain, /JS and /AA
// dictionary is read once a report however many places share it; once the
// allowance is spent nothing more is read and the report says "truncated".
// The JavaScript sources of an action chain under each key, in the order the
// chain gives them (the action, then its /Next, depth first, each object once,
// at most 1,000 objects of the chain: actions, /Next arrays and any other
// entry they hold count alike). A source is cut after the last character
// whose written form ends within 4 MB; only the first 16 MB of a /JS stream
// are decoded (one FlateDecode stops there; a stream with a filter chain or
// a predictor that could decode past them, or past what the report may still
// decode, is not decoded, and its source is empty and cut), and a report
// reads and decodes at most 64 MB from /JS streams in all, a chain charged
// what its stages could produce (report.h). Each /JS is decoded once a
// report and held for it, and a report holds at most 16 MB of decoded text
// (4 bytes a character): past that, and once the report's 16 MB are spent,
// nothing more is decoded.
// Sources are charged to the 16 MB as they are written. A key whose chain
// holds no JavaScript is left out. A cut source or chain sets the entry's
// "truncated", wherever the source is reached from.
//
// Action = { "s": "URI", "uriHex": "..." } | { "s": "Named", "name": "Print" }
//        | { "s": "ResetForm", "fields": [Text], "refs": [[n, g]],
//            "flags": 0 }
//        | { "s": "SubmitForm", "submit": { "fileKind": "string" | "spec" |
//            "other", "file": Text, "specFile": Text,
//            "specUnicodeFile": Text, "fields": [Text], "refs": [[n, g]],
//            "flags": 4 } }
//        | { "s": "GoTo", "destination": Dest }
//        | { "s": "Launch" | "GoToR", "fileKind": "string" | "spec" |
//            "other", "fileHex": "...", "fileSpecFHex": "...",
//            "fileSpecUFHex": "..." }
//        | { "s": "<other /S>" }
// "fields" and "refs" are a /Fields array's entries: one written as a
// reference is in "refs", whatever it refers to, a text string included; one
// written as a string is in "fields"; any other is left out. PDF.js reads
// /Fields the same way. "flags" is /Flags as an integer, 0 when it is not a
// number. "submit" is null when the report's budget could not take it. A
// submit's "fileKind" says what /F is (absent when /F is absent or null): a
// string, whose text is "file", a file specification dictionary,
// whose /F and /UF text strings are "specFile" and "specUnicodeFile" (each
// absent when that entry is not a string), or anything else; nothing judges
// them or builds an address from them. A GoTo's "destination" is its /D,
// absent when it has none. Dest is the shape links.h describes, for a
// destination of this file, a named one's bytes cut at 512 KB.
//
// Lock = { "action": "Include", "fields": [Text], "refs": [[n, g]] }
// A /Lock or /TransformParams dictionary: "action" is /Action when it is a
// name, "fields" and "refs" its /Fields as an action's.
//
// Signature = { "references": [ Lock & { "method": "FieldMDP", "p": 1 } ] }
// A signature dictionary's /Reference: one entry for each entry that is a
// dictionary whose /TransformParams is a dictionary, in order, written as a
// Lock of /TransformParams, with "method" its /TransformMethod when that is a
// name and "p" /TransformParams' /P when that is a number.

// { "kind": "none" | "acroform" | "xfa", "needAppearances": false,
//   "da": Text, "q": 0, "docMdp": Signature,
//   "signatures": [ { "field": "approval", "signature": Signature,
//                     "lock": Lock, "truncated": true } ],
//   "fields": [ {
//     "name": "header.ref", "objectNumber": 9, "generation": 0,
//     "origin": "acroform" | "recovered",
//     "kind": "text" | "checkbox" | "radio" | "button" | "combo" | "list" |
//             "signature" | "unknown",
//     "flags": 0, "valueKind": "string", "value": Text,
//     "defaultValueKind": "none", "defaultValueNull": true,
//     "selectedIndices": [1, 2], "selectedIndicesOwn": true,
//     "options": [ { "exportValue": "gb",
//     "displayValue": "United Kingdom" } ], "maxLength": 6, "topIndex": 0,
//     "tooltip": "Header", "opt": [Text | null], "walkIndex": 3,
//     "signature": Signature, "lock": Lock,
//     "widgets": [ {
//       "objectNumber": 10, "generation": 0, "page": 0, "annotIndex": 17,
//       "rect": [...], "rectOk": true, "flags": 4, "hasAppearance": true,
//       "appearance": "states", "states": ["Off", "Yes"], "as": "Off",
//       "onState": "Yes", "exportValue": "Yes",
//       "borderStyle": {...}, "border": [...], "borderColor": [...],
//       "backgroundColor": [...], "rotation": 90, "caption": Text,
//       "rotate": 90, "q": 1, "tooltip": Text, "da": Text, "pmd": true,
//       "paperMetadataInherited": true, "valueName": "Yes",
//       "defaultValueName": "Off", "defaultAppearanceFont": "Helvetica",
//       "selectedIndices": [1],
//       "scripts": Scripts,
//       "action": Action & { "next": [Action, ...] },
//       "destination": Dest,
//       "truncated": true } ],
//     "truncated": true } ],
//   "groups": [ {
//     "name": "group.sub", "objectNumber": 8, "generation": 0,
//     "walkIndex": 1, "field": 4, "t": Text | null,
//     "parentIsWalkParent": false, "subtype": "Widget",
//     "kids": [ { "ref": [10, 0] | null, "dictionary": true, "hasT": true,
//                 "hasKids": false, "t": Text | null,
//                 "parentIsWalkParent": false } ],
//     "borderColor": [...], "backgroundColor": [...], "rotation": 90,
//     "caption": Text, "rotate": 90, "page": 0, "scripts": Scripts,
//     "truncated": true } ],
//   "fieldsRoot": [ { "ref": [7, 0] | null, "dictionary": true, "hasT": true,
//                     "hasKids": true, "t": Text | null,
//                     "parentIsWalkParent": false } ],
//   "calculationOrder": [3, -1], "calculationOrderRefs": [[11, 0], null],
//   "fieldTreeDepth": 2, "fieldTreeRevisits": false, "tooLarge": false,
//   "truncated": false }
//
// The form is read as EPDFForm_LoadModel reads it: the /AcroForm field tree
// merged by full name and joined with a sweep of every page's /Annots, so a
// widget /Fields does not reach still gives its field ("origin":
// "recovered"). PDFium loads the field tree 33 levels deep and leaves out a
// field with no name. "kind" is the form's kind as the catalog declares it;
// "needAppearances", "da" and "q" are /AcroForm's. "docMdp" is the catalog's
// /Perms /DocMDP when it is a dictionary, a Signature.
//
// "signatures" comes before "fields" and is charged to the budget first, so
// a form whose fields the budget cuts still gives every signature and lock.
// It has an entry for each field, in the order of "fields", whose /FT,
// inherited, is the name Sig and whose own /V or own /Lock is a dictionary:
// "field" its full name, "signature" and "lock" as the field's own
// "signature" and "lock" give them, each present when the file has it; the
// field's entry in "fields" keeps both. On a form that loads, the entries
// are PDFium's fields: a second dictionary merged under the same full name
// adds no signature or /Lock of its own (only the first dictionary's are
// read). A form refused as "tooLarge" gives every dictionary of the walk
// "groups" describes that qualifies, named by its full name, so there the
// same file can list such a second dictionary too; and the walk stops at
// 50,000 dictionaries, so signatures past them are missing and a caller must
// not take the list as complete when "tooLarge" is set ("truncated" does not
// say so). A cut entry has "truncated": true and ends the list, whatever
// cut it (the budget, or a cap inside its signature or lock), and the report
// says "truncated": a cut entry is always the last. In a form refused as
// "tooLarge" the names are read within the name allowances "tooLarge"
// describes, taken afresh: an entry whose name they cannot take (one over
// 64 KB among them) has "field": "" and "truncated": true.
//
// A field: "name" its full name; "objectNumber" and "generation" absent for
// a direct dictionary; "kind" PDFium's reading of /FT and /Ff; "flags" /Ff,
// inherited. "valueKind" is /V's type, inherited: "none" (absent or null),
// "string", "name", "array" or "other", and "value" is present for the first
// three: a text string's Text, a name, or an array whose strings are Text,
// whose names are { "name": "<name>" } and whose other entries are null. A
// name the report's budget cannot take is null, and the field "truncated".
// "valueNull" is present, and true, when /V is there as null (the nearest
// dictionary along /Parent that has /V gives null); without it a "none" /V is
// absent. A /V that refers to an object the file does not hold counts as
// absent, as PDFium reads it, and the lookup goes on up /Parent; some
// readers take such a reference as null instead. "defaultValueKind",
// "defaultValue" and "defaultValueNull" are /DV's. "selectedIndices" is /I,
// read from the same dictionaries as /V (the field's, then along /Parent, the
// nearest that has it), for a field of any kind: its entries as numbers as
// written (null for one that is not a number), at most 1,000,000, or null
// when /I is not an array; absent when no dictionary has /I or it is null. It
// may disagree with /V and with /Opt; nothing reconciles them.
// "selectedIndicesOwn", beside "selectedIndices", says whether the field's own
// dictionary holds /I (false: it was inherited). "opt" is a checkbox's or a
// radio's /Opt, inherited as /V is: its text strings as Text, any other entry
// null, at most 1,000,000 entries; null when /Opt is not an array, absent
// when no dictionary has it or it is null. "walkIndex" is the place of the
// field's dictionary in the walk "groups" describes, absent when the walk did
// not reach it (a field the page sweep recovered, or one past a cap). With
// it come "t" and "parentIsWalkParent", as for a group.
// "options" is /Opt of a choice field as PDFium reads it, each string read
// as AppendDecodedText reads one (report.h): at most its first 2 MB + 4
// bytes, for 1 MB written. "maxLength" is
// /MaxLen of a text field, present when it is not 0. "topIndex" is a list
// box's /TI. "tooltip" is the field dictionary's own /TU. "signature" is
// given when /FT, inherited, is the name Sig and the field's own /V is a
// dictionary: that dictionary as a Signature. "lock" is the field's own
// /Lock when it is a dictionary, a Lock, whatever the field's kind. Which
// fields a lock or a transform covers is the caller's to work out.
//
// A widget, in the order the field lists them: "page" is the index of the
// page whose /Annots holds it and "annotIndex" its place there, both -1 when
// no page holds it. Widgets with no object number cannot be told apart from
// any other direct dictionary, and are matched by the dictionary itself.
// "onState" (the name of the first state of /AP /N that is not Off) and
// "exportValue" (its /Opt entry when the field has /Opt, else onState as
// text, read as an option is) are a checkbox's or a radio's. "borderColor"
// (/MK /BC),
// "backgroundColor" (/MK /BG) are numbers as written, any length;
// "rotation" is /MK /R and "caption" /MK /CA. "q", "da" are inherited along
// /Parent; "tooltip" is the widget's own /TU and "pmd" true when the widget
// has /PMD. "scripts" holds /AA's actions by their keys, and "A" for the
// widget's own /A. Here the report applies a rule: /AA is merged along
// /Parent, each key from the nearest dictionary (the widget first) whose
// action under it holds JavaScript. That is how PDF.js reads a widget's
// actions, and the viewer's reader follows it today. "action" is the
// widget's own /A when it is a dictionary, an Action, with "next": the
// actions of its /Next chain, depth first (an action, then its own /Next,
// then the next entry of the array that held it), each dictionary once, /A
// included, at most 1,000, each an Action without a "next" of its own;
// absent when the chain holds no action. A chain cut by that cap, or an
// array of /Next read only 1,001 entries far, sets "truncated". Each action
// of the chain is charged 1 KB. "destination" is the widget's /Dest, as a
// Dest, when /A is not a dictionary and /Dest is present. "pmd" is the
// widget's own; "paperMetadataInherited" is true when the widget or a
// dictionary along /Parent has /PMD, whatever it holds. "valueName" and
// "defaultValueName" are /V and /DV when they are names, each taken from the
// nearest dictionary along /Parent that has the key, the widget first.
// "defaultAppearanceFont" is the /BaseFont name of the font the widget's /DA
// names in its first Tf, /DA read as PDFium's CPDF_DefaultAppearance reads it
// (along /Parent, then /AcroForm's when that gives none), found in the
// widget's own /DR /Font, else in /AcroForm /DR /Font, each step a
// dictionary and /BaseFont a name; absent when neither has it.
// For a Launch or GoToR action, "fileKind" says what /F is (absent when /F is
// absent or null): a string, whose bytes are "fileHex", a file specification
// dictionary, whose /F and /UF strings are "fileSpecFHex" and
// "fileSpecUFHex" (each absent when that entry is not a string), or anything
// else. The bytes are the file's, unchanged; no address is built from them
// and nothing judges them. Each byte string, "uriHex" too, writes at most
// 512 KB of bytes. A Launch action's /Win, /Mac and /Unix are not read.
//
// A widget of a list or combo box whose dictionary is not the field's also
// gives "selectedIndices": the widget's own /I (not inherited), the same
// shape, absent when it has none. PDF.js reads /I from the widget alone. A
// checkbox's or a radio's widget whose dictionary is not the field's gives
// "opt": its own /Opt, the same shape as the field's, absent when it has
// none. PDF.js looks /Opt up from the widget, then along /Parent.
//
// "groups": the dictionaries of the field tree that have /Kids. A walk visits
// /Fields depth first, each array in the file's order: a dictionary, then its
// /Kids. Each dictionary is visited the first time it is reached, each /Kids
// array is read once, the walk goes 1,000 levels deep and visits at most
// 50,000 dictionaries (a cap met says "truncated"), and a /Kids loop ends
// where it reaches a dictionary already visited. Every visited dictionary,
// widgets included, takes the next "walkIndex" from 0; the indices of the
// groups and of the fields' dictionaries, sorted, give the order the walk
// visits them, with gaps where it visited widgets. PDF.js follows only
// references in /Fields and /Kids; a "ref" of null shows a direct entry, which
// this walk visits too. "fieldsRoot" is /AcroForm /Fields in the file's order,
// each entry as a kid below, at most 50,000, so the walk can be done again
// from the root; it is [] without /Fields and when "tooLarge".
//
// A group is every visited dictionary with a /Kids array, a field's own
// dictionary included (PDF.js gives each such dictionary an entry of its own):
// a parent of fields, a radio's or a field's dictionary above its widgets, a
// dictionary PDFium left out (no name, or deeper than its 33 levels), or a
// second dictionary with a field's full name, which PDFium merges into the
// first. "objectNumber" and "generation" are absent for a direct dictionary.
// "field" is the index in "fields" of the field whose own dictionary it is,
// absent for any other, and absent too when the list of fields was cut short
// before that field was written. "name" is its full name as PDFium builds it
// (the /T of it and its /Parent chain, an empty /T left out). PDF.js builds
// a name from the walk instead: the names above it in the walk, then its own
// /T, and /Parent only when it has no /T; "t" and "parentIsWalkParent" give
// what that needs. "t" is the dictionary's own /T, present whenever the key
// is (as "hasT" and PDF.js's has() read it): Text when it is a string ("" for
// an empty one), null when it is anything else (null, a reference to an
// object the file lacks, another type), absent when it has no /T key.
// "parentIsWalkParent" is present, and false, only when its /Parent is not
// the dictionary whose /Kids the walk reached it through (for an entry of
// /Fields, when it has a /Parent at all). "subtype" is its /Subtype when that
// is a name (PDF.js skips a /Link and what lies under it). "kids" is its
// /Kids in the file's order, at most 50,000: "ref" the entry as a reference
// (null when it is written direct), "dictionary" whether it resolves to a
// dictionary, and for one that does whether it has the keys /T and /Kids,
// its "t", and "parentIsWalkParent" false when its /Parent is not the
// dictionary whose /Kids lists it (for "fieldsRoot", when it has a /Parent).
// So "t" and "parentIsWalkParent" are given for every dictionary the walk
// lists, whether or not it is a group or a field: a widget kid with its own
// /T under a bare first widget, which PDF.js names "parent.t" as a field of
// its own, included. An entry is charged 128 bytes, at least what it writes
// besides its "t" text (at most 123), and its "t" text what it writes.
// PDFium treats a dictionary's kids as widgets when its first kid has neither,
// PDF.js names a kid without /T by its parent, and the consumer can apply
// either rule from these facts. "borderColor", "backgroundColor", "rotation"
// and "caption" are its own /MK's, as for a widget. "rotate" is its own
// /Rotate, a number or null, absent when it has none; PDF.js takes a
// container's or a widget's rotation from /Rotate when the dictionary has no
// /MK dictionary (/MK /R otherwise). A widget gives "rotate" too. "page" is
// the index of the page /P names, -1 when /P is not a page of the file,
// absent with no /P.
// "scripts" is read as a widget's: /AA merged along /Parent, each key from the
// nearest dictionary (the group first) whose action holds JavaScript, and "A"
// the group's own /A only; its kids' scripts are not merged into it. Groups
// and "fieldsRoot" are charged to the fields' half of the report. A group cut
// by a cap (its /Kids past 50,000) or by the budget says "truncated"; once the
// budget is spent the list ends there. When "tooLarge", "groups" is [].
//
// "calculationOrder" has an entry for each entry of /AcroForm /CO: the index
// in "fields" of the field whose full name its dictionary has (as
// CPDF_InteractiveForm::GetFieldInCalculationOrder finds it), or -1;
// "calculationOrderRefs" the same
// entries as references, null for one that is not a reference. The field is
// the first written whose full name is the entry's, found in a table of the
// names written. The names are read within the name allowances "tooLarge" describes,
// taken afresh: from the first entry they cannot take (one whose name is
// over 64 KB, or once the entries' names have cost them) each entry is -1
// and the report says "truncated". No name is read when "fields" is empty.
// "fieldTreeDepth" is the deepest level of /Fields and /Kids below /Fields
// (1 for a top-level field), and "fieldTreeRevisits" whether the walk reached
// a dictionary or a /Kids array a second time (a loop, or one shared). The
// walk reads each dictionary and each /Kids array once and goes 1,000 levels
// deep.
//
// "tooLarge": the form is refused, not cut short. When the field tree holds
// more than 50,000 dictionaries, or those and the dictionaries the page sweep
// would add to the form number more than 50,000, PDFium's form is not loaded
// and "fields"
// is []. A form of 49,000 fields loads and reports in under a second, and a
// report lists at most about 8,000 fields, so the cap bounds the time and
// memory a form may take, not what a report can show. /CO is still reported.
// The sweep adds each widget annotation outside the tree with /FT along
// /Parent, and with it what PDFium loads for it: every dictionary under the
// top of the widget's /Parent chain (32 levels up at most) that the tree
// does not hold, each counted once.
// The form is refused the same way when its names cost too much to read.
// PDFium reads the full name of every field it loads, each /T along /Parent
// put in front of the name so far, so a /T is copied once for each level from
// its dictionary down to the one named. A name costs those bytes (the bytes
// of each /T times the levels from it down) and 16 a level, and the names of
// every dictionary of the field tree and every dictionary the sweep would
// add may cost 64 MB (67,108,864) in all: fields that share one long /T, or
// that sit under a long chain of /Parent, pass it. PDFium also keeps the
// names, as text of 4 bytes a character, so one full name may hold at most
// 64 KB (65,536 bytes) of /T and all of them 16 MB (16,777,216) between them;
// names in real files are under 1 KB.
//
// "truncated": a cap cut the report short. At most 50,000 fields and 50,000
// /CO entries; the fields take at most half the report, charged as they are
// written (keys 1 KB an entry, a number 16 bytes, text, names and scripts what
// they write), so /CO always fits and objects the file shares between many
// fields or widgets cannot grow one entry past the cap. A field or widget cut
// by the budget has "truncated": true and ends the list.
char* INK_Form(FPDF_DOCUMENT doc);

// { "document": [ { "name": Text, "source": "..." } ],
//   "documentActions": { "OpenAction": [...], "WC": [...], "WS": [...],
//                        "DS": [...], "WP": [...], "DP": [...] },
//   "pageActions": [ { "page": 0, "scripts": { "O": [...], "C": [...] } } ],
//   "truncated": false }
// "document" is the /Names /JavaScript name tree in the tree's order, one
// entry for each source of each name's chain. "documentActions" holds the
// catalog's /OpenAction when it is an action and /AA, as Scripts.
// "pageActions" has an entry for each page whose /AA holds JavaScript, every
// page of the file in order. The name tree is walked 1,000 levels deep, each
// node, /Names array and /Kids array once, and at most 50,000 nodes and 50,000
// names are read. Sources are charged to the 16 MB as they are read, and the
// report stops, "truncated", when it is spent.
char* INK_Scripts(FPDF_DOCUMENT doc);

// { "title": Text, "author": Text, "encrypted": true,
//   "openedAs": "user" | "owner" | "none" }
// "title" and "author" are /Info's /Title and /Author when they are strings.
// "encrypted" says whether the trailer has /Encrypt. "openedAs" is "none"
// when it has not, "owner" when the document holds owner rights (the owner
// password opened it, or EPDF_SetRuntimeOwnerPermissions gave them), else
// "user".
char* INK_Doc_Facts(FPDF_DOCUMENT doc);

#ifdef __cplusplus
}  // extern "C"
#endif

#endif  // INKBAR_FORM_H_
