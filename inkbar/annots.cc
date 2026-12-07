// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Edward Coleridge Smith
//
// See annots.h. The reports read dictionaries directly, and an appearance
// stream with PDFium's content tokenizer (CPDF_StreamParser),
// which loads no font; the draw goes through EPDF_RenderAnnotBitmap, which
// draws without writing.

#include "inkbar/annots.h"

#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "core/fpdfapi/page/cpdf_form.h"
#include "core/fpdfapi/page/cpdf_page.h"
#include "core/fpdfapi/page/cpdf_streamcontentparser.h"
#include "core/fpdfapi/page/cpdf_streamparser.h"
#include "core/fpdfapi/parser/cpdf_array.h"
#include "core/fpdfapi/parser/cpdf_dictionary.h"
#include "core/fpdfapi/parser/cpdf_document.h"
#include "core/fpdfapi/parser/cpdf_name.h"
#include "core/fpdfapi/parser/cpdf_number.h"
#include "core/fpdfapi/parser/cpdf_object.h"
#include "core/fpdfapi/parser/cpdf_reference.h"
#include "core/fpdfapi/parser/cpdf_stream.h"
#include "core/fpdfapi/parser/fpdf_parser_utility.h"
#include "core/fpdfdoc/cpdf_annot.h"
#include "core/fpdfdoc/cpdf_defaultappearance.h"
#include "core/fxcrt/fx_coordinates.h"
#include "core/fxcrt/fx_number.h"
#include "core/fxcrt/retain_ptr.h"
#include "core/fxcrt/span.h"
#include "fpdfsdk/cpdfsdk_helpers.h"
#include "inkbar/json.h"
#include "inkbar/report.h"
#include "public/epdf_view.h"
#include "public/fpdf_annot.h"

namespace {

using inkbar::json::AppendName;
using inkbar::report::AppendFileText;
using inkbar::report::AppendKey;
using inkbar::report::AppendNextKey;
using inkbar::report::AppendNumber;
using inkbar::report::AppendNumbers;
using inkbar::report::AppendFileName;
using inkbar::report::AppendRef;
using inkbar::report::Budget;
using inkbar::report::kEntryCost;
using inkbar::report::kItemCost;
using inkbar::report::Boolean;
using inkbar::report::EntryFor;
using inkbar::report::kMaxNumbers;
using inkbar::report::kMaxReportBytes;
using inkbar::report::kMaxTextBytes;

constexpr size_t kMaxAnnots = 200000;
constexpr size_t kMaxStructObjects = 1000000;
// Room kept for the keys that close a report.
constexpr size_t kClosing = 256;

const CPDF_Array* ArrayFor(const CPDF_Dictionary* dict,
                           const char* key,
                           RetainPtr<const CPDF_Object>* hold) {
  *hold = EntryFor(dict, key);
  return *hold ? (*hold)->AsArray() : nullptr;
}

// ,"key":[numbers] when |key| is an array, at most kMaxNumbers of them.
void AppendNumbersFor(std::string* out,
                      const CPDF_Dictionary* dict,
                      const char* key,
                      const char* name,
                      Budget* budget,
                      bool* cut) {
  RetainPtr<const CPDF_Object> hold;
  const CPDF_Array* array = ArrayFor(dict, key, &hold);
  if (!array) {
    return;
  }
  AppendNextKey(out, name);
  AppendNumbers(out, array, kMaxNumbers, budget, cut);
}

void AppendTextFor(std::string* out,
                   const CPDF_Dictionary* dict,
                   const char* key,
                   const char* name,
                   Budget* budget,
                   bool* cut) {
  RetainPtr<const CPDF_Object> value = EntryFor(dict, key);
  if (!value || !value->IsString()) {
    return;
  }
  AppendNextKey(out, name);
  AppendFileText(out, value->GetString(), kMaxTextBytes, budget, cut);
}

void AppendNameFor(std::string* out,
                   const CPDF_Dictionary* dict,
                   const char* key,
                   const char* name,
                   Budget* budget,
                   bool* cut) {
  RetainPtr<const CPDF_Object> value = EntryFor(dict, key);
  if (!value || !value->IsName()) {
    return;
  }
  AppendNextKey(out, name);
  AppendFileName(out, value->GetString(), budget, cut);
}

// The deepest the forms an appearance paints are followed: PDFium's own
// kMaxFormLevel (cpdf_streamcontentparser.cpp), counted the same way, the
// appearance being level 0. PDFium leaves a form past it empty.
constexpr int kMaxFormDepth = 40;
// The height of a form that paints forms past that depth wherever it is
// painted, as one that paints itself does.
constexpr int kTooDeep = kMaxFormDepth + 1;
// The work of one inline image stepped over, beside a unit for each 64
// bytes of it: PDFium's reader builds the image's dictionary and copies its
// data.
constexpr size_t kInlineImageWork = 16;
// The most bytes one report may read ahead of inline images. After a BI the
// walk, like PDFium, reads on to the first keyword to learn whether an
// image follows, and comes back when none does, so content can make it
// read the same bytes over and over. A real image's dictionary is some 100
// bytes. Once the bytes are spent a walk that meets a BI stops.
constexpr size_t kMaxLookaheadBytes = 4 * 1024 * 1024;
// The longest /DA read for the font it names. A real one is under 100
// bytes; a longer one gives no font and cuts the entry.
constexpr size_t kMaxDefaultAppearanceBytes = 4096;
// The most bytes one report may scan for language escapes, over all the
// text strings of its annotations, at most kMaxTextBytes of each.
constexpr size_t kMaxEscapeScanBytes = 64 * 1024 * 1024;
// The most graphics states q may hold saved at once over the whole walk of
// one appearance, the forms it paints included; a real appearance nests a
// handful. Past it the walk stops and gives no style.
constexpr size_t kMaxSavedStates = 1024;
// The work one report may spend reading appearances: a unit for each token,
// 1,024 for each form stream read, one for each 64 bytes stored, and
// kResourceWork for each resource dictionary looked at and each entry read
// from it. A real appearance takes a few hundred; once a report has spent
// it, the free texts after it get no "appearanceText" or "appearanceStroke"
// and the graphics states of the appearances after it are cut.
constexpr size_t kMaxStyleWork = 16 * 1024 * 1024;
constexpr size_t kFormWork = 1024;
// The work of looking for one resource dictionary of an appearance or of a
// form it paints (its /ExtGState for the graphics states, its /XObject for a
// form to paint), and of each entry read from one: a reference resolved and
// a few keys looked up, where a token costs one unit. Charged whether or not
// the look finds anything, so many appearances with nothing to report still
// spend the report's work.
constexpr size_t kResourceWork = 4;
// The most one appearance or form stream may decode to, and be stored in; a
// real free text appearance is a few KB. A larger one, or one with a filter
// other than one FlateDecode, stops the walk.
constexpr size_t kMaxAppearanceBytes = 1024 * 1024;
constexpr size_t kMaxAppearanceStoredBytes = 2 * 1024 * 1024;
// The most bytes one report may decode from appearance streams.
constexpr size_t kMaxStyleDecodeBytes = 64 * 1024 * 1024;
// The most operands kept for an operator, as PDFium's content parser keeps.
constexpr size_t kMaxOperands = 16;

// The most key names an entry lists.
constexpr size_t kMaxKeys = 256;
// The most /ExtGState entries read for one appearance, the forms it paints
// included, and the most distinct values given in each of
// "appearanceAlpha"'s lists and "appearanceBlend".
constexpr size_t kMaxGraphicsStates = 64;
constexpr size_t kMaxStateValues = 16;
// The work one report may spend reading /RC streams: each is charged its
// stored bytes, at most 2 MB (the most the bounded decode reads for a 1 MB
// cap), and what it decodes to, or the whole 1 MB cap when it did not decode
// within it. Once less than one stream's worst case (3 MB) is left, the free
// texts after it get no "richText" and are cut. Real rich text is a few KB.
constexpr size_t kMaxRichTextDecodeBytes = 64 * 1024 * 1024;
constexpr size_t kRichTextStoredCharge = 2 * kMaxTextBytes;

// The text style of the first text an appearance stream shows: the font size
// scaled to the stream's space (not finite when none), the fill colour's
// components (empty when none can be given), where the text starts and the
// font it is shown in.
struct TextStyle {
  float font_size = NAN;
  std::vector<float> color;
  // The text origin through the text matrix and the transformation matrix,
  // the appearance's own /Matrix included: a point of the space ISO 32000-1
  // 12.5.5 fits onto /Rect.
  CFX_PointF origin;
  // The /BaseFont of the font resource the Tf in force names, when it is a
  // name.
  std::optional<ByteString> font;
  // Whether that font's descriptor, or its descendant's, holds a font file.
  bool font_embedded = false;
};

// The colour an appearance strokes its paths in: that of the first stroke
// (empty when it cannot be given), and whether a later stroke used another.
struct StrokeFacts {
  bool seen = false;
  std::vector<float> color;
  bool mixed = false;
  // The first stroked path is one closed rectangle with its sides along
  // the axes.
  bool rect = false;
};

// The graphics states of an appearance and of the forms it paints: the
// distinct /ca, /CA and /BM values of their /ExtGState entries, how many
// entries were read, whether a cap or an unreadable form cut them, and
// whether the appearance's own content paints a form.
struct StateFacts {
  std::set<float> fill;
  std::set<float> stroke;
  std::set<ByteString> blend;
  size_t read = 0;
  bool cut = false;
  bool paints_form = false;
};

// What one report keeps of an appearance stream: the style and
// stroke of a free text's, and the graphics states of any annotation's.
struct Appearance {
  RetainPtr<const CPDF_Stream> stream;
  bool style_read = false;
  // The style walk ended before the end of the appearance, or left a form
  // out: what it gives may not be all there is.
  bool style_cut = false;
  std::optional<TextStyle> text;
  StrokeFacts stroke;
  std::optional<StateFacts> states;
};

// What the annotations of one report share: the document, the page's
// resources, and what each appearance stream gave.
struct Context {
  CPDF_Document* doc;
  RetainPtr<const CPDF_Dictionary> page_resources;
  std::map<const CPDF_Stream*, Appearance> appearances;
  // What is left of kMaxStyleWork and of kMaxStyleDecodeBytes.
  size_t style_work = kMaxStyleWork;
  size_t style_decode = kMaxStyleDecodeBytes;
  size_t style_lookahead = kMaxLookaheadBytes;
  // What is left of kMaxEscapeScanBytes.
  size_t escape_scan = kMaxEscapeScanBytes;
  // The font /AcroForm's /DA names, read once a report: whether it was
  // read, the name (empty when there is none), and whether the string was
  // too long to read.
  bool form_da_read = false;
  ByteString form_da_font;
  bool form_da_long = false;
  // What is left of kMaxRichTextDecodeBytes.
  size_t rich_text_decode = kMaxRichTextDecodeBytes;
};

// The page's /Resources as CPDF_Page finds them (GetPageAttr()): the first
// level, from the page up its /Parent chain, whose /Resources is any object
// gives them, and they are none when that object is no dictionary.
RetainPtr<const CPDF_Dictionary> PageResources(const CPDF_Dictionary* page) {
  std::set<const CPDF_Dictionary*> seen;
  RetainPtr<const CPDF_Dictionary> level = pdfium::WrapRetain(page);
  for (int depth = 0; level && depth <= inkbar::report::kMaxDepth &&
                      seen.insert(level.Get()).second;
       ++depth) {
    if (RetainPtr<const CPDF_Object> resources =
            level->GetDirectObjectFor("Resources")) {
      return resources->GetDict();
    }
    level = level->GetDictFor("Parent");
  }
  return nullptr;
}

// A colour as PDFium's content parser holds it: the number of components of
// its space (0 when the space is not a gray, RGB or CMYK one, or cannot be
// told) and the values it paints with (empty when they cannot be given).
// cs and CS change the space and leave the values: PDFium paints in the
// colour it had until an operator sets one.
struct ColorModel {
  size_t components = 1;
  std::vector<float> values = {0.0f};
};

// The part of the graphics state the facts depend on, saved and restored
// with it by q and Q as PDFium's content parser does (its text matrix and
// text position are part of the state it saves).
struct StyleState {
  CFX_Matrix ctm;
  CFX_Matrix text_matrix;
  // The text position and the start of its line, in text space.
  CFX_PointF text_pos;
  CFX_PointF text_line;
  float leading = 0;
  float rise = 0;
  float horz_scale = 1;
  bool has_font = false;
  float font_size = 0;
  // The font resource Tf named, when the resources in force hold it.
  RetainPtr<const CPDF_Dictionary> font;
  ColorModel fill;
  ColorModel stroke;
  // Whether the line cap is round: PDFium strokes a closed single point
  // only then.
  bool round_cap = false;
  // The text rendering mode Tr set, 0 to 7.
  int text_mode = 0;
};

struct Operand {
  bool is_number = false;
  float number = 0;
  // A name, decoded; or for any other object, the object.
  ByteString name;
  RetainPtr<const CPDF_Object> object;
};

// An operand as PDFium's GetString() reads it: a name's or a string's
// bytes, nothing for a number.
ByteString StringOf(const Operand* operand) {
  if (!operand || operand->is_number) {
    return ByteString();
  }
  return operand->object ? operand->object->GetString() : operand->name;
}

// An operand as PDFium's GetNumber() reads it: 0 for anything but a number.
float NumberOf(const Operand& operand) {
  if (operand.is_number) {
    return operand.number;
  }
  return operand.object ? operand.object->GetNumber() : 0.0f;
}

// PDFium reads /Subtype as a name or a string.
bool IsForm(const RetainPtr<const CPDF_Object>& object) {
  const CPDF_Stream* form = object ? object->AsStream() : nullptr;
  return form && form->GetDict()->GetByteStringFor("Subtype") == "Form";
}

// Whether |font|'s descriptor, or for a Type 0 font its first descendant's,
// holds a font file stream. Nothing is loaded.
bool HasFontFile(const CPDF_Dictionary* font) {
  RetainPtr<const CPDF_Dictionary> holder = pdfium::WrapRetain(font);
  if (font->GetByteStringFor("Subtype") == "Type0") {
    RetainPtr<const CPDF_Array> descendants =
        font->GetArrayFor("DescendantFonts");
    holder = descendants ? descendants->GetDictAt(0) : nullptr;
  }
  RetainPtr<const CPDF_Dictionary> descriptor =
      holder ? ToDictionary(holder->GetDirectObjectFor("FontDescriptor"))
             : nullptr;
  if (!descriptor) {
    return false;
  }
  for (const char* key : {"FontFile", "FontFile2", "FontFile3"}) {
    if (ToStream(descriptor->GetDirectObjectFor(key))) {
      return true;
    }
  }
  return false;
}

// Whether PDFium loads the font dictionary |font| (CPDF_Font::Create()),
// told from the dictionary alone. A Type 1, TrueType or Type 3 font always
// loads, and any other /Subtype but Type0 is read as Type 1. A Type 0 font
// (CPDF_CIDFont::Load()) fails without exactly one descendant that is a
// dictionary, and without an /Encoding that is a name or a stream. Nothing
// later in a load fails it.
bool FontLoads(const CPDF_Dictionary* font) {
  if (font->GetByteStringFor("Subtype") != "Type0") {
    return true;
  }
  RetainPtr<const CPDF_Array> descendants =
      font->GetArrayFor("DescendantFonts");
  if (!descendants || descendants->size() != 1 || !descendants->GetDictAt(0)) {
    return false;
  }
  RetainPtr<const CPDF_Object> encoding = font->GetDirectObjectFor("Encoding");
  return encoding && (encoding->IsName() || encoding->IsStream());
}

// Whether PDFium makes |font| a Type 3 font.
bool IsType3(const CPDF_Dictionary* font) {
  return font && font->GetByteStringFor("Subtype") == "Type3";
}

// Which way the font |font| writes, as PDFium has it once loaded. Only a
// Type 0 font can write down the page: one whose /Encoding is a name does
// when the name ends in V, and one whose /Encoding is a stream says so
// inside the stream, which is not read.
enum class Writing { kAcross, kDown, kUnknown };
Writing WritingOf(const CPDF_Dictionary* font) {
  if (!font || font->GetByteStringFor("Subtype") != "Type0") {
    return Writing::kAcross;
  }
  RetainPtr<const CPDF_Object> encoding = font->GetDirectObjectFor("Encoding");
  if (!encoding || !encoding->IsName()) {
    return Writing::kUnknown;
  }
  ByteString name = encoding->GetString();
  if (!name.IsEmpty() && name[0] == '/') {
    name = name.Substr(1);
  }
  if (name.IsEmpty()) {
    return Writing::kUnknown;
  }
  return name.Back() == 'V' ? Writing::kDown : Writing::kAcross;
}

bool AllFinite(const std::vector<float>& values) {
  return std::all_of(values.begin(), values.end(),
                     [](float value) { return std::isfinite(value); });
}

// Whether a CalGray, CalRGB or Lab dictionary has the white point PDFium
// needs to load the space (GetWhitePoint() in cpdf_colorspace.cpp).
bool HasWhitePoint(const CPDF_Array* space) {
  RetainPtr<const CPDF_Dictionary> dict = space->GetDictAt(1);
  RetainPtr<const CPDF_Array> white =
      dict ? dict->GetArrayFor("WhitePoint") : nullptr;
  return white && white->size() == 3 && white->GetFloatAt(0) > 0.0f &&
         white->GetFloatAt(1) == 1.0f && white->GetFloatAt(2) > 0.0f;
}

// The path under construction as PDFium's content parser holds it, kept
// only as far as it decides whether a painting operator adds a path object:
// whether it has no point, one or more, and what the last point is. It
// belongs to one content stream, not to the state q saves. It also keeps
// the first five points and whether any came from a curve, to tell a path
// that is one closed rectangle.
class PathModel {
 public:
  void MoveTo(const CFX_PointF& point) {
    if (points_ > 0 && !back_closed_ && back_is_move_ && current_ == point) {
      return;
    }
    current_ = point;
    start_ = point;
    if (points_ > 0 && back_is_move_ && !back_closed_) {
      // PDFium moves the point it has.
      if (count_ >= 1 && count_ <= first_.size()) {
        first_[count_ - 1] = point;
      }
      return;
    }
    Push(/*is_move=*/true, /*closed=*/false);
  }

  void LineTo(const CFX_PointF& point) {
    current_ = point;
    if (points_ > 0) {
      Push(/*is_move=*/false, /*closed=*/false);
    }
  }

  // v starts its curve at the current point.
  const CFX_PointF& current() const { return current_; }

  void LineToAndClose(const CFX_PointF& point) {
    current_ = point;
    if (points_ > 0) {
      Push(/*is_move=*/false, /*closed=*/true);
    }
  }

  void Close() {
    if (points_ == 0) {
      return;
    }
    if (start_ != current_) {
      LineToAndClose(start_);
    } else {
      back_closed_ = true;
    }
  }

  // b*: the line back to the start, whatever the current point.
  void CloseToStart() { LineToAndClose(start_); }

  void Rect(float x, float y, float w, float h) {
    MoveTo({x, y});
    LineTo({x + w, y});
    LineTo({x + w, y + h});
    LineTo({x, y + h});
    LineToAndClose({x, y});
  }

  void Clip() { clip_ = true; }

  // The points last added are a curve's.
  void Curve() { curved_ = true; }

  // Whether the path is one closed subpath of four straight sides and
  // nothing else (re, or a move and three or four lines closed), and
  // through |ctm| a rectangle with its sides along the axes, within a
  // thousandth of its larger side, and some width and height.
  bool IsRect(const CFX_Matrix& ctm) const {
    if (count_ != 5 || moves_ != 1 || curved_ || !back_closed_ ||
        first_[4] != first_[0]) {
      return false;
    }
    std::array<CFX_PointF, 4> corners;
    for (size_t i = 0; i < 4; ++i) {
      corners[i] = ctm.Transform(first_[i]);
      if (!std::isfinite(corners[i].x) || !std::isfinite(corners[i].y)) {
        return false;
      }
    }
    const float width = std::max(std::fabs(corners[2].x - corners[0].x),
                                 std::fabs(corners[2].y - corners[0].y));
    const float slack = width * 0.001f;
    const auto same = [slack](float a, float b) {
      return std::fabs(a - b) <= slack;
    };
    // The first side lies along x and the second along y, or the other way.
    const bool flat = same(corners[0].y, corners[1].y) &&
                      same(corners[1].x, corners[2].x) &&
                      same(corners[2].y, corners[3].y) &&
                      same(corners[3].x, corners[0].x);
    const bool upright = same(corners[0].x, corners[1].x) &&
                         same(corners[1].y, corners[2].y) &&
                         same(corners[2].x, corners[3].x) &&
                         same(corners[3].y, corners[0].y);
    return (flat || upright) && corners[0].x != corners[2].x &&
           corners[0].y != corners[2].y;
  }

  // A painting operator, n included: whether PDFium adds a path object for
  // it, which it strokes when the operator strokes. One point makes an
  // object only when it is a closed move under a round cap and no clip is
  // pending. The path is then empty.
  bool Paint(bool round_cap) {
    const bool clip = clip_;
    clip_ = false;
    const int points = points_;
    points_ = 0;
    count_ = 0;
    moves_ = 0;
    curved_ = false;
    if (points == 0) {
      return false;
    }
    if (points == 1) {
      return !clip && back_is_move_ && back_closed_ && round_cap;
    }
    return true;
  }

 private:
  void Push(bool is_move, bool closed) {
    points_ = std::min(points_ + 1, 2);
    back_is_move_ = is_move;
    back_closed_ = closed;
    if (count_ < first_.size()) {
      first_[count_] = current_;
    }
    count_ = std::min(count_ + 1, first_.size() + 1);
    if (is_move) {
      moves_ = std::min(moves_ + 1, 2);
    }
  }

  // 0, 1, or 2 for two or more.
  int points_ = 0;
  bool back_is_move_ = false;
  bool back_closed_ = false;
  bool clip_ = false;
  CFX_PointF start_;
  CFX_PointF current_;
  // The first five points, how many points there are (six for more), how
  // many of them are moves (two for more), and whether a curve added any.
  std::array<CFX_PointF, 5> first_;
  size_t count_ = 0;
  int moves_ = 0;
  bool curved_ = false;
};

// Reads an appearance stream with PDFium's content tokenizer, following the
// operators as PDFium's content parser (cpdf_streamcontentparser.cpp) does,
// operand for operand: a name or a string where it reads a string, the
// operand counts it insists on, the forms it enters. No font is loaded and
// nothing is kept on the document.
//
// It always reads the graphics states: every entry of the /ExtGState in the
// resources of the stream; of each form it paints with Do, to any depth
// PDFium draws, the entries the form's content names with gs; and where
// content draws with resources that have no /ExtGState of their own, or
// with the page's, the page's entries it names with gs. A blend mode set
// inside an isolated or knockout group cuts the facts.
//
// With |with_style| (a free text) it reads the whole content, the forms it
// paints included, for the style of the first text shown and the colour of
// the paths stroked. It follows q and Q, cm, the text positioning operators
// (BT, Tm, Td, TD, T*, TL, Ts, Tz, and the line moves of ' and "), Tf, the
// font and line cap gs sets, J, the fill and stroke colour operators (g,
// rg, k, cs, sc, scn and G, RG, K, CS, SC, SCN), the path operators and Do
// of a form, whose /Matrix and resources it applies as PDFium does. The
// first text is that of the first operator that shows any (Tj, ', " with a
// string that is not empty, TJ with one) once a font is set. A stroke is S,
// s, B, B*, b or b* for which PDFium adds a path object.
//
// Without it only Do, gs and inline images are followed, a form is entered
// once for the resources it is drawn with, and content is read only when
// its XObject resources may hold a form or a gs in it would name a page
// entry.
//
// An inline image is stepped over by PDFium's own reader, which sizes the
// data from the image dictionary. One with a filter, or in a colour space
// whose component count only loading it would tell, cannot be stepped over
// that way: the walk stops and the graphics states are cut.
//
// The walk takes its work from |*work|, and stops once that is spent, a
// stream cannot be read within the caps or kMaxSavedStates states are
// saved. A stopped walk gives no style and no stroke, and style_cut() says
// so, as it does when a form deeper than PDFium draws was left out.
class AppearanceReader {
 public:
  AppearanceReader(CPDF_Document* doc,
                   const CPDF_Dictionary* page_resources,
                   size_t* work,
                   size_t* decode,
                   size_t* lookahead,
                   bool with_style)
      : doc_(doc),
        page_resources_(page_resources),
        work_(work),
        decode_(decode),
        lookahead_(lookahead),
        with_style_(with_style) {}

  void Read(const CPDF_Stream* stream) {
    RetainPtr<const CPDF_Dictionary> own =
        stream->GetDict()->GetDictFor("Resources");
    const CPDF_Dictionary* resources =
        CPDF_Form::ChooseResourcesDict(own.Get(), nullptr, page_resources_);
    if (IsApartGroup(stream->GetDict().Get())) {
      ++isolated_;
    }
    ReadStates(resources);
    const bool needs_content = NeedsContent(resources);
    if (with_style_ || needs_content) {
      int height = 0;
      ReadForm(stream, nullptr, StyleState(), 0, &height);
    }
    if (isolated_again_ &&
        std::any_of(states_.blend.begin(), states_.blend.end(), Blends)) {
      states_.cut = true;
    }
    if (stopped_) {
      text_.reset();
      stroke_ = StrokeFacts();
      // A form or a gs may have gone unread.
      if (needs_content) {
        states_.cut = true;
      }
    }
  }

  // Whether the walk stopped before the end of the appearance or left out
  // a form deeper than PDFium draws.
  bool style_cut() const { return stopped_ || deep_skipped_ || unread_; }
  const std::optional<TextStyle>& text() const { return text_; }
  const StrokeFacts& stroke() const { return stroke_; }
  const StateFacts& states() const { return states_; }

 private:
  // Whether |mode| is a blend mode other than the two that paint over.
  static bool Blends(const ByteString& mode) {
    return mode != "Normal" && mode != "Compatible";
  }

  // Whether the form |dict| is a transparency group that is isolated or
  // knockout, /S and /I read as PDFium reads them: its content is put
  // together apart from what is under it.
  static bool IsApartGroup(const CPDF_Dictionary* dict) {
    RetainPtr<const CPDF_Dictionary> group = dict->GetDictFor("Group");
    if (!group || group->GetByteStringFor("S") != "Transparency") {
      return false;
    }
    for (const char* key : {"I", "K"}) {
      if (group->GetIntegerFor(key) != 0 || group->GetBooleanFor(key, false)) {
        return true;
      }
    }
    return false;
  }

  // Takes |units| of work; false, and the walk stopped, once it is spent.
  // A walk stopped for another reason takes nothing and leaves what the
  // report has left for later annotations.
  bool Work(size_t units) {
    if (stopped_) {
      return false;
    }
    if (units > *work_) {
      *work_ = 0;
      stopped_ = true;
      return false;
    }
    *work_ -= units;
    return true;
  }

  // The appearance draws with content the walk does not read: every fact
  // is cut.
  void Unread() {
    unread_ = true;
    states_.cut = true;
  }

  // Adds the /ca, /CA and /BM of one /ExtGState entry, read as PDFium's
  // CPDF_AllStates::ProcessExtGS() reads them: its keys in order, each told
  // by its first four bytes, a value that is not a number alpha 0, an
  // infinite one the 1 or 0 PDFium clamps it to, and /BM a name or a
  // string, or the first entry of an array. A soft mask that is a
  // dictionary, and a /Font that names a Type 3 font in |resources|, draw
  // with content the walk does not read, and cut the facts. At most
  // kMaxGraphicsStates entries are read over the whole walk and
  // kMaxStateValues values kept in each list; past either, or once the work
  // is spent, the facts are cut. Each entry is charged kResourceWork and a
  // unit for each of its keys.
  void AddState(const CPDF_Object* entry, const CPDF_Dictionary* resources) {
    if (states_.read == kMaxGraphicsStates || !Work(kResourceWork)) {
      states_.cut = true;
      return;
    }
    ++states_.read;
    const CPDF_Dictionary* state = entry ? entry->AsDictionary() : nullptr;
    if (!state) {
      return;
    }
    const auto add_number = [this](std::set<float>* values,
                                   const CPDF_Object* object) {
      float value = object->GetNumber();
      if (std::isnan(value)) {
        return;
      }
      if (std::isinf(value)) {
        value = value > 0 ? 1.0f : 0.0f;
      }
      if (values->size() == kMaxStateValues && !values->count(value)) {
        states_.cut = true;
        return;
      }
      values->insert(value);
    };
    CPDF_DictionaryLocker locker(state);
    for (const auto& item : locker) {
      if (!Work(1)) {
        states_.cut = true;
        return;
      }
      RetainPtr<const CPDF_Object> value =
          item.second ? item.second->GetDirect() : nullptr;
      if (!value) {
        continue;
      }
      switch (item.first.GetID()) {
        case FXBSTR_ID('c', 'a', 0, 0):
          add_number(&states_.fill, value.Get());
          break;
        case FXBSTR_ID('C', 'A', 0, 0):
          add_number(&states_.stroke, value.Get());
          break;
        case FXBSTR_ID('B', 'M', 0, 0): {
          const CPDF_Array* array = value->AsArray();
          const ByteString mode =
              array ? array->GetByteStringAt(0) : value->GetString();
          // A mode with no characters names no blend mode.
          if (mode.IsEmpty()) {
            break;
          }
          // Inside an isolated or knockout group it does not blend with
          // what is under the annotation.
          if (isolated_ > 0 && Blends(mode)) {
            states_.cut = true;
          }
          if (states_.blend.size() == kMaxStateValues &&
              !states_.blend.count(mode)) {
            states_.cut = true;
          } else {
            states_.blend.insert(mode);
          }
          break;
        }
        case FXBSTR_ID('S', 'M', 'a', 's'):
          if (value->IsDictionary()) {
            Unread();
          }
          break;
        case FXBSTR_ID('F', 'o', 'n', 't'):
          if (const CPDF_Array* font = value->AsArray()) {
            if (IsType3(FontFor(resources, font->GetByteStringAt(0)).Get())) {
              Unread();
            }
          }
          break;
        default:
          break;
      }
    }
  }

  // The font dictionary the resources content is drawn with hold under
  // |name|, as PDFium's FindFont() looks it up.
  RetainPtr<const CPDF_Dictionary> FontFor(const CPDF_Dictionary* resources,
                                           const ByteString& name) {
    RetainPtr<const CPDF_Dictionary> fonts = CPDF_Form::ChooseResourcesOfType(
        resources, page_resources_, "Font");
    return fonts ? ToDictionary(fonts->GetDirectObjectFor(name.AsStringView()))
                 : nullptr;
  }

  // Adds every entry of the /ExtGState of |resources|, the resources the
  // appearance's own content is drawn with, once a walk. The page's own are not
  // read whole: content drawn with them adds the entries it names (see
  // NamedStates()). The look is charged kResourceWork, whether or not it
  // finds anything.
  void ReadStates(const CPDF_Dictionary* resources) {
    if (!Work(kResourceWork)) {
      states_.cut = true;
      return;
    }
    if (!resources || resources == page_resources_) {
      return;
    }
    RetainPtr<const CPDF_Dictionary> states =
        resources->GetDictFor("ExtGState");
    if (!states || !state_lists_read_.insert(states.Get()).second) {
      return;
    }
    CPDF_DictionaryLocker locker(states);
    for (const auto& item : locker) {
      if (states_.cut && (stopped_ || states_.read == kMaxGraphicsStates)) {
        break;
      }
      RetainPtr<const CPDF_Object> entry =
          item.second ? item.second->GetDirect() : nullptr;
      AddState(entry.Get(), resources);
    }
  }

  // A form the appearance paints is charged the look ReadStates() takes,
  // though its states count only as its content names them.
  void LookAtForm() {
    if (!Work(kResourceWork)) {
      states_.cut = true;
    }
  }

  // The /ExtGState a gs in content drawn with |resources| looks its name up
  // in, when ReadStates() has not read all of it: that of a form the
  // appearance paints, whose entries count only when its content names
  // them, and the page's, which PDFium falls back on when the resources
  // have none (and uses when a stream has no resources at all). nullptr
  // when every entry gs can name was read.
  RetainPtr<const CPDF_Dictionary> NamedStates(
      const CPDF_Dictionary* resources) {
    RetainPtr<const CPDF_Dictionary> states =
        CPDF_Form::ChooseResourcesOfType(resources, page_resources_,
                                         "ExtGState");
    return states && !state_lists_read_.count(states.Get()) ? states : nullptr;
  }

  // Whether the XObject resources content drawn with |resources| uses may
  // hold a form: true when one of the first kMaxGraphicsStates entries is a
  // form, when there are more entries than that, and when the work ran out.
  // The look and each entry read are charged kResourceWork.
  bool MayPaintForm(const CPDF_Dictionary* resources) {
    if (!Work(kResourceWork)) {
      return true;
    }
    RetainPtr<const CPDF_Dictionary> xobjects =
        CPDF_Form::ChooseResourcesOfType(resources, page_resources_, "XObject");
    if (!xobjects) {
      return false;
    }
    size_t read = 0;
    CPDF_DictionaryLocker locker(xobjects);
    for (const auto& item : locker) {
      if (read++ == kMaxGraphicsStates || !Work(kResourceWork) ||
          IsForm(xobjects->GetDirectObjectFor(item.first.AsStringView()))) {
        return true;
      }
    }
    return false;
  }

  // Whether the resources content drawn with |resources| uses hold what
  // the walk does not read into: a tiling pattern (a stream) among the
  // first kMaxGraphicsStates /Pattern entries or a Type 3 font among the
  // first of /Font; true as well when either has more entries, and when the
  // work ran out. The looks and each entry read are charged kResourceWork.
  bool MayHoldUnread(const CPDF_Dictionary* resources) {
    for (const char* type : {"Pattern", "Font"}) {
      if (!Work(kResourceWork)) {
        return true;
      }
      RetainPtr<const CPDF_Dictionary> entries =
          CPDF_Form::ChooseResourcesOfType(resources, page_resources_, type);
      if (!entries) {
        continue;
      }
      size_t read = 0;
      CPDF_DictionaryLocker locker(entries);
      for (const auto& item : locker) {
        if (read++ == kMaxGraphicsStates || !Work(kResourceWork)) {
          return true;
        }
        RetainPtr<const CPDF_Object> entry =
            item.second ? item.second->GetDirect() : nullptr;
        if (entry && (entry->IsStream() || IsType3(entry->AsDictionary()))) {
          return true;
        }
      }
    }
    return false;
  }

  // Whether content drawn with |resources| has to be read for the graphics
  // states: it may paint a form, a gs in it would name a page entry, or it
  // may draw with a tiling pattern or a Type 3 font.
  bool NeedsContent(const CPDF_Dictionary* resources) {
    const bool may_paint = MayPaintForm(resources);
    const bool may_hold = MayHoldUnread(resources);
    return may_paint || may_hold || NamedStates(resources);
  }

  // Steps over an inline image after its BI, as PDFium does. A keyword
  // other than ID ahead of the data means there is no image: the content
  // carries on just after the BI. Otherwise PDFium's own
  // CPDF_StreamContentParser::ReadInlineImage() moves |parser| past the
  // data, sized from the image dictionary, and the EI. That reader would
  // run a filter's decoder and load a named colour space, so the dictionary
  // is read first: with a /Filter, or a colour space that is neither a name
  // nor one whose component count is plain to see, the walk stops and the
  // graphics states are cut. False when the walk stopped.
  bool StepOverInlineImage(CPDF_StreamParser* parser,
                           const CPDF_Dictionary* resources) {
    const uint32_t start = parser->GetPos();
    bool exact = true;
    // The bytes read ahead are taken from the report's allowance, checked
    // after each element so one read never passes it by more than a stream.
    const auto read_ahead = [this, parser, start]() {
      const size_t passed = parser->GetPos() - start;
      if (passed >= *lookahead_) {
        *lookahead_ = 0;
        stopped_ = true;
        states_.cut = true;
        return false;
      }
      return true;
    };
    if (*lookahead_ == 0) {
      stopped_ = true;
      states_.cut = true;
      return false;
    }
    while (true) {
      const CPDF_StreamParser::ElementType type = parser->ParseNextElement();
      if (!Work(1) || !read_ahead()) {
        return false;
      }
      if (type == CPDF_StreamParser::ElementType::kKeyword &&
          parser->GetWord() != "ID") {
        *lookahead_ -= parser->GetPos() - start;
        parser->SetPos(start);
        return true;
      }
      if (type != CPDF_StreamParser::ElementType::kName) {
        break;
      }
      const ByteString key(parser->GetWord().Substr(1));
      RetainPtr<const CPDF_Object> value =
          parser->ReadNextObject(false, false, 0);
      if (!read_ahead()) {
        return false;
      }
      if (!value) {
        continue;
      }
      if (key == "F" || key == "Filter" ||
          ((key == "CS" || key == "ColorSpace") && !value->IsName())) {
        exact = false;
      }
    }
    *lookahead_ -= parser->GetPos() - start;
    parser->SetPos(start);
    if (exact) {
      CPDF_StreamContentParser::ReadInlineImage(
          parser, doc_,
          [this, resources, &exact](const ByteString& name) {
            return InlineColorSpace(resources, name, &exact);
          });
    }
    if (!exact) {
      stopped_ = true;
      states_.cut = true;
      return false;
    }
    return Work(kInlineImageWork + (parser->GetPos() - start) / 64);
  }

  // The colour space an inline image names in the resources, for PDFium's
  // reader to size the data with. PDFium takes one bit and one component
  // when the resources lack the name, and that is what nullptr gives. For
  // anything the resources hold it takes the image's own bits, and the
  // components of the space when it loads or three when it does not. A name
  // is returned as it is, which loads nothing. For the rest PDFium would
  // load the space, so a device name with the same count stands in where
  // the count is plain: three for a space that cannot load (an object that
  // is no array, an empty array, an array of one entry that is no name, a
  // family PDFium does not know), for CalRGB and for Lab, and for a CalGray
  // one when it loads and three when it does not. Any other space clears
  // |*exact|. Families are told as CPDF_ColorSpace::AllocateColorSpace()
  // tells them, by their first four bytes.
  RetainPtr<const CPDF_Object> InlineColorSpace(
      const CPDF_Dictionary* resources,
      const ByteString& name,
      bool* exact) {
    RetainPtr<const CPDF_Dictionary> spaces =
        CPDF_Form::ChooseResourcesOfType(resources, page_resources_,
                                         "ColorSpace");
    RetainPtr<const CPDF_Object> space =
        spaces ? spaces->GetDirectObjectFor(name.AsStringView()) : nullptr;
    if (!space || space->IsName()) {
      return space;
    }
    const char* stand_in = "DeviceRGB";
    const CPDF_Array* array = space->AsArray();
    if (array && array->size() == 1) {
      // PDFium reads [x] as x.
      RetainPtr<const CPDF_Object> only = array->GetDirectObjectAt(0);
      if (only && only->IsName()) {
        return only;
      }
      if (only && only->IsArray()) {
        *exact = false;
        return nullptr;
      }
    } else if (array && array->size() > 1) {
      RetainPtr<const CPDF_Object> family = array->GetDirectObjectAt(0);
      switch (family ? family->GetString().AsStringView().GetID() : 0) {
        case FXBSTR_ID('C', 'a', 'l', 'G'):
          if (HasWhitePoint(array)) {
            stand_in = "DeviceGray";
          }
          break;
        case FXBSTR_ID('C', 'a', 'l', 'R'):
        case FXBSTR_ID('L', 'a', 'b', 0):
          break;
        case FXBSTR_ID('I', 'C', 'C', 'B'):
        case FXBSTR_ID('I', 'n', 'd', 'e'):
        case FXBSTR_ID('I', 0, 0, 0):
        case FXBSTR_ID('S', 'e', 'p', 'a'):
        case FXBSTR_ID('D', 'e', 'v', 'i'):
        case FXBSTR_ID('P', 'a', 't', 't'):
          *exact = false;
          return nullptr;
        default:
          break;
      }
    }
    return doc_->New<CPDF_Name>(stand_in);
  }

  // Reads one form with |state| as it stands where it is painted, the
  // appearance being depth 0, and sets |*height| to how many forms deep its
  // content paints (kTooDeep when that is past what PDFium draws at any
  // depth). Do does not come here for a form deeper than kMaxFormDepth. A
  // form that paints itself is entered again, as PDFium enters it, until
  // that depth.
  void ReadForm(const CPDF_Stream* stream,
                const CPDF_Dictionary* parent_resources,
                const StyleState& state,
                int depth,
                int* height) {
    if (stopped_ || depth > kMaxFormDepth) {
      return;
    }
    if (Work(kFormWork)) {
      ReadContent(stream, parent_resources, state, depth, height);
    }
  }

  void ReadContent(const CPDF_Stream* stream,
                   const CPDF_Dictionary* parent_resources,
                   const StyleState& painted_with,
                   int depth,
                   int* height) {
    RetainPtr<const CPDF_Dictionary> dict = stream->GetDict();
    RetainPtr<const CPDF_Dictionary> own = dict->GetDictFor("Resources");
    const CPDF_Dictionary* resources = CPDF_Form::ChooseResourcesDict(
        own.Get(), parent_resources, page_resources_);
    // Charged and bounded before anything is decoded: a stream stored or
    // decoding past its cap, or past what the report may still decode, stops
    // the walk.
    const size_t stored = stream->GetRawSize();
    if (stored > kMaxAppearanceStoredBytes || !Work(stored / 64)) {
      stopped_ = true;
      return;
    }
    std::optional<DataVector<uint8_t>> decoded = inkbar::report::DecodeWhole(
        stream, std::min(kMaxAppearanceBytes, *decode_));
    if (!decoded.has_value()) {
      // A stream that does not decode within the cap cost as much to try.
      *decode_ -= std::min(*decode_, kMaxAppearanceBytes);
      stopped_ = true;
      return;
    }
    *decode_ -= decoded->size();
    // A form's content starts at its /Matrix, then the CTM it is painted
    // with. Its text matrix, text position, leading, rise and horizontal
    // scale start afresh, as PDFium starts a form's; the font, the colours
    // and the line cap come with it.
    StyleState state = painted_with;
    state.ctm = dict->GetMatrixFor("Matrix") * state.ctm;
    state.text_matrix = CFX_Matrix();
    state.text_pos = CFX_PointF();
    state.text_line = CFX_PointF();
    state.leading = 0;
    state.rise = 0;
    state.horz_scale = 1;
    const RetainPtr<const CPDF_Dictionary> named_states =
        NamedStates(resources);
    const pdfium::span<const uint8_t> data = decoded.value();
    CPDF_StreamParser parser(data);
    std::vector<Operand> operands;
    std::vector<StyleState> saved;
    // The states this form leaves saved are given back when it ends.
    struct Release {
      size_t* held;
      std::vector<StyleState>* saved;
      ~Release() { *held -= saved->size(); }
    } release{&saved_held_, &saved};
    // A painted form that is an isolated or knockout group holds what its
    // content and the forms under it add. The appearance's own is counted
    // in Read().
    struct Apart {
      int* count;
      bool is;
      ~Apart() { *count -= is ? 1 : 0; }
    } apart{&isolated_, depth > 0 && IsApartGroup(dict.Get())};
    if (apart.is) {
      ++isolated_;
    }
    PathModel path;
    // After a moveto PDFium reads path operators with a reader of its own
    // (ParsePathObject()), which keeps up to six numbers, takes each
    // operator without counting them and ends at anything else.
    bool path_run = false;
    std::array<float, 6> run = {};
    size_t run_count = 0;
    const auto number = [&operands](size_t from_end) {
      return from_end < operands.size()
                 ? NumberOf(operands[operands.size() - 1 - from_end])
                 : 0.0f;
    };
    // The point two operands give, the last being |from_end|.
    const auto point = [&number](size_t from_end) {
      return CFX_PointF(number(from_end + 1), number(from_end));
    };
    const auto matrix = [&number]() {
      return CFX_Matrix(number(5), number(4), number(3), number(2), number(1),
                        number(0));
    };
    // The |count| numbers that end the operands, in order.
    const auto last_numbers = [&number](size_t count) {
      std::vector<float> values;
      for (size_t i = count; i > 0; --i) {
        values.push_back(number(i - 1));
      }
      return values;
    };
    // sc, scn, SC and SCN with |count| operands for numbers: PDFium leaves
    // the colour as it is when there are none or the space has more
    // components, and else draws with the first of them.
    const auto set_color = [&last_numbers](ColorModel* color, size_t count) {
      if (count == 0) {
        return;
      }
      if (color->components == 0) {
        // A colour in a space that cannot be given.
        color->values.clear();
        return;
      }
      if (color->components > count) {
        return;
      }
      color->values = last_numbers(count);
      color->values.resize(color->components);
    };
    const auto next_line = [&state]() {
      state.text_line.y -= state.leading;
      state.text_pos = state.text_line;
    };
    while (true) {
      const CPDF_StreamParser::ElementType type = parser.ParseNextElement();
      if (type == CPDF_StreamParser::ElementType::kEndOfData || !Work(1)) {
        return;
      }
      if (type != CPDF_StreamParser::ElementType::kKeyword) {
        Operand operand;
        if (type == CPDF_StreamParser::ElementType::kNumber) {
          operand.is_number = true;
          operand.number = FX_Number(parser.GetWord()).GetFloat();
          if (path_run && run_count < run.size()) {
            run[run_count++] = operand.number;
          }
        } else {
          path_run = false;
          if (type == CPDF_StreamParser::ElementType::kName) {
            operand.name = PDF_NameDecode(parser.GetWord().Substr(1));
          } else {
            operand.object = parser.GetObject();
          }
        }
        if (!with_style_ && operands.size() == 2) {
          // Only the last two operands are needed, for Do, gs, scn and Tf.
          operands.erase(operands.begin());
        } else if (operands.size() == kMaxOperands) {
          operands.erase(operands.begin());
        }
        operands.push_back(std::move(operand));
        continue;
      }
      const ByteString op(parser.GetWord());
      const Operand* last = operands.empty() ? nullptr : &operands.back();
      const size_t count = operands.size();
      if (path_run) {
        bool taken = true;
        if (op == "m") {
          path.MoveTo({run[0], run[1]});
        } else if (op == "l") {
          path.LineTo({run[0], run[1]});
        } else if (op == "c") {
          path.LineTo({run[0], run[1]});
          path.LineTo({run[2], run[3]});
          path.LineTo({run[4], run[5]});
          path.Curve();
        } else if (op == "v") {
          path.LineTo(path.current());
          path.LineTo({run[0], run[1]});
          path.LineTo({run[2], run[3]});
          path.Curve();
        } else if (op == "y") {
          path.LineTo({run[0], run[1]});
          path.LineTo({run[2], run[3]});
          path.LineTo({run[2], run[3]});
          path.Curve();
        } else if (op == "h") {
          path.Close();
        } else if (op == "re") {
          path.Rect(run[0], run[1], run[2], run[3]);
        } else {
          taken = false;
        }
        if (taken) {
          run_count = 0;
          operands.clear();
          continue;
        }
        path_run = false;
      }
      if (op == "Do") {
        // The operands are let go before the form is read, so the objects
        // they hold are not kept at every depth. |last| is not used after
        // this.
        const ByteString form_name = StringOf(last);
        operands.clear();
        RetainPtr<const CPDF_Dictionary> xobjects =
            CPDF_Form::ChooseResourcesOfType(resources, page_resources_,
                                             "XObject");
        RetainPtr<const CPDF_Object> named =
            xobjects ? xobjects->GetDirectObjectFor(form_name.AsStringView())
                     : nullptr;
        RetainPtr<const CPDF_Stream> form = ToStream(named);
        if (IsForm(form) && depth == kMaxFormDepth) {
          // PDFium leaves a form this deep empty. Another reader may draw
          // it, so the facts are cut.
          states_.cut = true;
          deep_skipped_ = true;
          *height = kTooDeep;
        } else if (IsForm(form)) {
          if (depth == 0) {
            states_.paints_form = true;
          }
          RetainPtr<const CPDF_Dictionary> form_own =
              form->GetDict()->GetDictFor("Resources");
          const CPDF_Dictionary* form_resources =
              CPDF_Form::ChooseResourcesDict(form_own.Get(), resources,
                                             page_resources_);
          int below = 0;
          if (with_style_) {
            LookAtForm();
            ReadForm(form.Get(), resources, state, depth + 1, &below);
          } else {
            // For the graphics states alone a form is entered once for the
            // resources it draws with: its own, or without any those of
            // each stream that paints it. Its height says whether PDFium
            // would draw all of it where it is painted again.
            const auto [entry, fresh] = entered_.insert(
                {{form.Get(), form_own ? nullptr : resources}, kEntering});
            if (fresh) {
              LookAtForm();
              if (NeedsContent(form_resources)) {
                ReadForm(form.Get(), resources, state, depth + 1, &below);
              }
              entry->second = below;
            } else if (entry->second == kEntering) {
              // It paints itself: PDFium enters it again until its limit
              // and leaves the next one empty.
              states_.cut = true;
              below = kTooDeep;
            } else {
              below = entry->second;
              if (depth + 1 + below > kMaxFormDepth) {
                states_.cut = true;
              }
              // What it added is not told apart from the rest.
              if (isolated_ > 0) {
                isolated_again_ = true;
              }
            }
          }
          *height = std::max(*height, std::min(below + 1, kTooDeep));
          if (stopped_) {
            return;
          }
        }
      } else if (op == "gs") {
        if (named_states || with_style_) {
          RetainPtr<const CPDF_Dictionary> states =
              CPDF_Form::ChooseResourcesOfType(resources, page_resources_,
                                               "ExtGState");
          RetainPtr<const CPDF_Dictionary> entry =
              states ? ToDictionary(states->GetDirectObjectFor(
                           StringOf(last).AsStringView()))
                     : nullptr;
          if (entry && named_states &&
              named_read_.insert(entry.Get()).second) {
            AddState(entry.Get(), resources);
            if (stopped_) {
              return;
            }
          }
          if (entry && with_style_) {
            ApplyState(entry.Get(), resources, &state);
          }
        }
      } else if (op == "BI") {
        if (!StepOverInlineImage(&parser, resources)) {
          return;
        }
      } else if ((op == "scn" || op == "SCN") &&
                 TilingPattern(resources, last)) {
        // Its cell is content the walk does not read, and it leaves no
        // colour to give.
        Unread();
        if (with_style_) {
          *(op == "scn" ? &state.fill : &state.stroke) = {0, {}};
        }
      } else if (!with_style_) {
        // Nothing else matters to the graphics states but a Type 3 font,
        // whose glyphs are content the walk does not read.
        if (op == "Tf" && count >= 2 &&
            IsType3(FontFor(resources, StringOf(&operands[count - 2])).Get())) {
          Unread();
        }
      } else if (op == "q") {
        if (saved_held_ == kMaxSavedStates) {
          stopped_ = true;
          return;
        }
        saved.push_back(state);
        ++saved_held_;
      } else if (op == "Q") {
        if (!saved.empty()) {
          state = std::move(saved.back());
          saved.pop_back();
          --saved_held_;
        }
      } else if (op == "cm") {
        state.ctm = matrix() * state.ctm;
      } else if (op == "BT" || op == "Tm") {
        state.text_matrix = op == "Tm" ? matrix() : CFX_Matrix();
        state.text_pos = CFX_PointF();
        state.text_line = CFX_PointF();
      } else if (op == "Td" || op == "TD") {
        state.text_line += point(0);
        state.text_pos = state.text_line;
        if (op == "TD") {
          state.leading = -number(0);
        }
      } else if (op == "TL") {
        state.leading = number(0);
      } else if (op == "T*") {
        next_line();
      } else if (op == "Ts") {
        state.rise = number(0);
      } else if (op == "Tz") {
        if (count == 1) {
          state.horz_scale = number(0) / 100;
        }
      } else if (op == "Tr") {
        // PDFium takes the whole part of the number, and a mode from 0 to
        // 7.
        const float mode = number(0);
        if (mode > -1.0f && mode < 8.0f) {
          state.text_mode = static_cast<int>(mode);
        }
      } else if (op == "Tf") {
        state.font_size = number(0);
        SetFont(resources,
                StringOf(count >= 2 ? &operands[count - 2] : nullptr),
                /*from_state=*/false, &state);
      } else if (op == "J") {
        // PDFium takes the whole part of the number.
        const float cap = number(0);
        state.round_cap = cap >= 1.0f && cap < 2.0f;
      } else if (op == "g" || op == "G") {
        ColorModel* color = op == "g" ? &state.fill : &state.stroke;
        *color = {1, last_numbers(1)};
      } else if (op == "rg" || op == "RG") {
        if (count == 3) {
          ColorModel* color = op == "rg" ? &state.fill : &state.stroke;
          *color = {3, last_numbers(3)};
        }
      } else if (op == "k" || op == "K") {
        if (count == 4) {
          ColorModel* color = op == "k" ? &state.fill : &state.stroke;
          *color = {4, last_numbers(4)};
        }
      } else if (op == "cs" || op == "CS") {
        SetSpace(resources, StringOf(last),
                 op == "cs" ? &state.fill : &state.stroke);
      } else if (op == "sc" || op == "SC") {
        set_color(op == "sc" ? &state.fill : &state.stroke,
                  std::min<size_t>(count, 4));
      } else if (op == "scn" || op == "SCN") {
        ColorModel* color = op == "scn" ? &state.fill : &state.stroke;
        if (!last) {
          // PDFium does nothing without an operand.
        } else if (!last->is_number && !last->object) {
          // A pattern: one the resources hold leaves no colour to give,
          // and PDFium ignores a name they lack.
          RetainPtr<const CPDF_Dictionary> patterns =
              CPDF_Form::ChooseResourcesOfType(resources, page_resources_,
                                               "Pattern");
          RetainPtr<const CPDF_Object> pattern =
              patterns ? patterns->GetDirectObjectFor(last->name.AsStringView())
                       : nullptr;
          if (pattern && (pattern->IsDictionary() || pattern->IsStream())) {
            *color = {0, {}};
          }
        } else {
          set_color(color, count);
        }
      } else if (op == "m") {
        if (count == 2) {
          path.MoveTo(point(0));
          path_run = true;
          run = {};
          run_count = 0;
        }
      } else if (op == "l") {
        if (count == 2) {
          path.LineTo(point(0));
        }
      } else if (op == "c") {
        path.LineTo(point(4));
        path.LineTo(point(2));
        path.LineTo(point(0));
        path.Curve();
      } else if (op == "v") {
        path.LineTo(path.current());
        path.LineTo(point(2));
        path.LineTo(point(0));
        path.Curve();
      } else if (op == "y") {
        path.LineTo(point(2));
        path.LineTo(point(0));
        path.LineTo(point(0));
        path.Curve();
      } else if (op == "h") {
        path.Close();
      } else if (op == "re") {
        path.Rect(number(3), number(2), number(1), number(0));
      } else if (op == "W" || op == "W*") {
        path.Clip();
      } else if (op == "S" || op == "B" || op == "B*") {
        const bool rect = path.IsRect(state.ctm);
        if (path.Paint(state.round_cap)) {
          Stroke(state, rect);
        }
      } else if (op == "s" || op == "b" || op == "b*") {
        if (op == "b*") {
          path.CloseToStart();
        } else {
          path.Close();
        }
        const bool rect = path.IsRect(state.ctm);
        if (path.Paint(state.round_cap)) {
          Stroke(state, rect);
        }
      } else if (op == "f" || op == "F" || op == "f*" || op == "n") {
        path.Paint(state.round_cap);
      } else if (op == "Tj" || op == "'" || op == "\"" || op == "TJ") {
        if (op != "Tj" && op != "TJ") {
          next_line();
        }
        ShowText(op == "TJ", last, &state);
      }
      operands.clear();
    }
  }

  // Tf and the /Font of a graphics state: the font resource |name|, looked
  // up as PDFium's FindFont() looks it up. When the resources hold no
  // dictionary under the name PDFium sets its stock font, so a font is set
  // and none can be named. When they hold one PDFium does not load (see
  // FontLoads()), Tf keeps the font there was, or none, and a graphics
  // state leaves none, so no text shows after it.
  void SetFont(const CPDF_Dictionary* resources,
               const ByteString& name,
               bool from_state,
               StyleState* state) {
    RetainPtr<const CPDF_Dictionary> font = FontFor(resources, name);
    if (!font || FontLoads(font.Get())) {
      state->has_font = true;
      state->font = std::move(font);
    } else if (from_state) {
      state->has_font = false;
      state->font = nullptr;
    }
  }

  // Whether |last| names a tiling pattern, a stream, in the resources.
  bool TilingPattern(const CPDF_Dictionary* resources, const Operand* last) {
    if (!last || last->is_number || last->object) {
      return false;
    }
    RetainPtr<const CPDF_Dictionary> patterns =
        CPDF_Form::ChooseResourcesOfType(resources, page_resources_,
                                         "Pattern");
    RetainPtr<const CPDF_Object> pattern =
        patterns ? patterns->GetDirectObjectFor(last->name.AsStringView())
                 : nullptr;
    return pattern && pattern->IsStream();
  }

  // What gs takes from the graphics state dictionary |entry| that the style
  // depends on, as CPDF_AllStates::ProcessExtGS() takes it: the keys in
  // order, each told by its first four bytes, so /Fontx is a /Font too and
  // the last such key wins. /Font [name size] sets the font, /LC the line
  // cap. Each key is charged a unit.
  void ApplyState(const CPDF_Dictionary* entry,
                  const CPDF_Dictionary* resources,
                  StyleState* state) {
    CPDF_DictionaryLocker locker(entry);
    for (const auto& item : locker) {
      if (!Work(1)) {
        return;
      }
      RetainPtr<const CPDF_Object> value =
          item.second ? item.second->GetDirect() : nullptr;
      if (!value) {
        continue;
      }
      switch (item.first.GetID()) {
        case FXBSTR_ID('F', 'o', 'n', 't'):
          if (const CPDF_Array* font = value->AsArray()) {
            state->font_size = font->GetFloatAt(1);
            SetFont(resources, font->GetByteStringAt(0), /*from_state=*/true,
                    state);
          }
          break;
        case FXBSTR_ID('L', 'C', 0, 0):
          state->round_cap = value->GetInteger() == 1;
          break;
        case FXBSTR_ID('S', 'M', 'a', 's'):
          if (value->IsDictionary()) {
            Unread();
          }
          break;
        default:
          break;
      }
    }
  }

  // A text showing operator with its last operand |last|. PDFium adds a
  // text object for a string that is not empty (a name's bytes count, as it
  // reads them), or for TJ an array that holds one, once a font is set; the
  // first one gives the style. The numbers of a TJ array ahead of its first
  // such string move the text position first, as PDFium moves it for
  // horizontal text.
  void ShowText(bool positioned, const Operand* last, StyleState* state) {
    bool shows = false;
    if (!positioned) {
      shows = !StringOf(last).IsEmpty();
    } else if (const CPDF_Array* array =
                   last && last->object ? last->object->AsArray() : nullptr) {
      bool any_string = false;
      float kerning = 0;
      for (size_t i = 0; i < array->size(); ++i) {
        RetainPtr<const CPDF_Object> entry = array->GetDirectObjectAt(i);
        if (!entry) {
          continue;
        }
        if (!entry->IsString()) {
          kerning += entry->GetNumber();
          continue;
        }
        any_string = true;
        if (!entry->GetString().IsEmpty()) {
          shows = true;
          break;
        }
      }
      // Numbers alone move the position across. Ahead of a string they
      // move it the way the font writes, once there is a font; where that
      // cannot be told the position is not known until an operator sets
      // it again.
      const Writing writing =
          any_string ? WritingOf(state->font.Get()) : Writing::kAcross;
      if (kerning == 0 || (any_string && !state->has_font)) {
        // Nothing moves.
      } else if (writing == Writing::kAcross) {
        state->text_pos.x -=
            kerning * state->font_size / 1000 * state->horz_scale;
      } else if (writing == Writing::kDown) {
        state->text_pos.y -= kerning * state->font_size / 1000;
      } else {
        state->text_pos.x = NAN;
      }
    }
    if (!shows || !state->has_font) {
      return;
    }
    if (IsType3(state->font.Get())) {
      Unread();
    }
    if (text_.has_value()) {
      return;
    }
    text_.emplace();
    if (std::isnan(state->text_pos.x)) {
      unread_ = true;
    }
    text_->font_size =
        state->font_size * (state->text_matrix * state->ctm).GetYUnit();
    // The fill colour is the text's only in a mode that fills. PDFium fills
    // a Type 3 font's text whatever the mode.
    if (state->text_mode % 2 == 0 || IsType3(state->font.Get())) {
      text_->color = state->fill.values;
    }
    text_->origin = state->ctm.Transform(state->text_matrix.Transform(
        CFX_PointF(state->text_pos.x, state->text_pos.y + state->rise)));
    if (state->font) {
      RetainPtr<const CPDF_Object> base =
          state->font->GetDirectObjectFor("BaseFont");
      if (base && base->IsName()) {
        text_->font = base->GetString();
      }
      text_->font_embedded = HasFontFile(state->font.Get());
    }
  }

  // A path stroked with |state|'s stroke colour: the first gives the
  // colour, and a later one in another colour, or in one that cannot be
  // given, makes it mixed.
  void Stroke(const StyleState& state, bool rect) {
    if (!stroke_.seen) {
      stroke_.seen = true;
      stroke_.color = state.stroke.values;
      stroke_.rect = rect;
    } else if (state.stroke.values != stroke_.color) {
      stroke_.mixed = true;
    }
  }

  // cs and CS: the colour space |name|, found as PDFium's FindColorSpace()
  // finds it: Pattern, the three device names (through /DefaultGray,
  // /DefaultRGB or /DefaultCMYK when the resources have one), else the
  // resources' entry, its family told by its first four bytes as
  // CPDF_ColorSpace::AllocateColorSpace() tells it. A device, calibrated or
  // ICC based gray, RGB or CMYK space takes components. Any other that
  // PDFium may load takes none, so a colour set in it cannot be given.
  // PDFium keeps the space it had when the resources lack the name or the
  // entry is no colour space it loads, and so does this. The values stay:
  // PDFium paints in the colour it had until an operator sets one.
  void SetSpace(const CPDF_Dictionary* resources,
                const ByteString& name,
                ColorModel* color) {
    RetainPtr<const CPDF_Dictionary> spaces =
        CPDF_Form::ChooseResourcesOfType(resources, page_resources_,
                                         "ColorSpace");
    const auto entry = [&spaces](ByteStringView key) {
      return spaces ? spaces->GetDirectObjectFor(key)
                    : RetainPtr<const CPDF_Object>();
    };
    RetainPtr<const CPDF_Object> space;
    size_t device = 0;
    if (name == "Pattern") {
      // PDFium makes the colour a pattern with none set and draws nothing.
      *color = {0, {}};
      return;
    }
    if (name == "DeviceGray") {
      device = 1;
      space = entry("DefaultGray");
    } else if (name == "DeviceRGB") {
      device = 3;
      space = entry("DefaultRGB");
    } else if (name == "DeviceCMYK") {
      device = 4;
      space = entry("DefaultCMYK");
    } else {
      space = entry(name.AsStringView());
      if (!space) {
        return;
      }
    }
    // -1 keeps the space, 0 leaves its colours unknown.
    int components = static_cast<int>(device);
    bool pattern = false;
    if (space) {
      components = -1;
      // PDFium reads [x] as x; a few levels cover any real file.
      for (int level = 0; level < 8 && space; ++level) {
        const CPDF_Array* array = space->AsArray();
        if (!array || array->size() != 1) {
          break;
        }
        space = array->GetDirectObjectAt(0);
      }
      if (!space) {
        return;
      }
      if (space->IsName()) {
        const ByteString stock = space->GetString();
        if (stock == "DeviceGray" || stock == "G") {
          components = 1;
        } else if (stock == "DeviceRGB" || stock == "RGB") {
          components = 3;
        } else if (stock == "DeviceCMYK" || stock == "CMYK") {
          components = 4;
        } else if (stock == "Pattern") {
          components = 0;
          pattern = true;
        }
      } else if (const CPDF_Array* array = space->AsArray()) {
        RetainPtr<const CPDF_Object> family = array->GetDirectObjectAt(0);
        if (array->size() < 2) {
          // Nested past the levels read: unknown. An empty array is no
          // space.
          components = array->IsEmpty() ? -1 : 0;
        } else {
          switch (family ? family->GetString().AsStringView().GetID() : 0) {
            case FXBSTR_ID('C', 'a', 'l', 'G'):
              if (HasWhitePoint(array)) {
                components = 1;
              }
              break;
            case FXBSTR_ID('C', 'a', 'l', 'R'):
              if (HasWhitePoint(array)) {
                components = 3;
              }
              break;
            case FXBSTR_ID('L', 'a', 'b', 0):
              if (HasWhitePoint(array)) {
                components = 0;
              }
              break;
            case FXBSTR_ID('I', 'C', 'C', 'B'): {
              RetainPtr<const CPDF_Stream> profile = array->GetStreamAt(1);
              const int n =
                  profile ? profile->GetDict()->GetIntegerFor("N") : 0;
              if (n == 1 || n == 3 || n == 4) {
                components = n;
              }
              break;
            }
            case FXBSTR_ID('I', 'n', 'd', 'e'):
            case FXBSTR_ID('I', 0, 0, 0):
            case FXBSTR_ID('S', 'e', 'p', 'a'):
            case FXBSTR_ID('D', 'e', 'v', 'i'):
              components = 0;
              break;
            case FXBSTR_ID('P', 'a', 't', 't'):
              components = 0;
              pattern = true;
              break;
            default:
              break;
          }
        }
      }
    }
    if (components < 0) {
      return;
    }
    color->components = static_cast<size_t>(components);
    if (pattern) {
      // As above: a pattern space starts with no pattern.
      color->values.clear();
    }
  }

  CPDF_Document* const doc_;
  const CPDF_Dictionary* const page_resources_;
  size_t* const work_;
  size_t* const decode_;
  size_t* const lookahead_;
  const bool with_style_;
  // The states q holds saved over the whole walk.
  size_t saved_held_ = 0;
  // The work or the saved states ran out, or a stream or an inline image
  // could not be read: no style is given.
  bool stopped_ = false;
  // A form deeper than PDFium draws was left out.
  bool deep_skipped_ = false;
  // The appearance draws with content the walk does not read (a tiling
  // pattern's cell, a Type 3 font's glyphs, a soft mask's group), or its
  // first text starts where the walk cannot tell.
  bool unread_ = false;
  // The /ExtGState dictionaries read whole, and the entries gs named.
  std::set<const CPDF_Dictionary*> state_lists_read_;
  // How many isolated or knockout groups the walk is inside, and whether a
  // form read before was painted again inside one.
  int isolated_ = 0;
  bool isolated_again_ = false;
  std::set<const CPDF_Dictionary*> named_read_;
  // Without |with_style_|, the forms entered, each with the resources it
  // was painted with when it has none of its own, and its height once it
  // is read (kEntering until then).
  static constexpr int kEntering = -1;
  std::map<std::pair<const CPDF_Stream*, const CPDF_Dictionary*>, int>
      entered_;
  std::optional<TextStyle> text_;
  StrokeFacts stroke_;
  StateFacts states_;
};

// What the report keeps for |stream|, made on first use.
Appearance* AppearanceFor(Context* context,
                          RetainPtr<const CPDF_Stream> stream) {
  const CPDF_Stream* key = stream.Get();
  Appearance* appearance = &context->appearances[key];
  if (!appearance->stream) {
    appearance->stream = std::move(stream);
  }
  return appearance;
}

// The style and stroke of |annot|'s normal appearance, as CPDF_Annot chooses
// it (/AP /N, or its state under /AS), read with the page's resources as the
// fallback, as it is drawn; nullptr when it has none. The same walk gives
// the stream's graphics states, kept for AppearanceStates().
const Appearance* AppearanceStyle(Context* context,
                                  const CPDF_Dictionary* annot) {
  RetainPtr<const CPDF_Stream> stream =
      GetAnnotAP(annot, CPDF_Annot::AppearanceMode::kNormal);
  if (!stream) {
    return nullptr;
  }
  Appearance* appearance = AppearanceFor(context, std::move(stream));
  if (!appearance->style_read) {
    AppearanceReader reader(context->doc, context->page_resources.Get(),
                            &context->style_work, &context->style_decode,
                            &context->style_lookahead,
                            /*with_style=*/true);
    reader.Read(appearance->stream.Get());
    appearance->style_read = true;
    appearance->style_cut = reader.style_cut();
    appearance->text = reader.text();
    appearance->stroke = reader.stroke();
    if (!appearance->states.has_value()) {
      appearance->states = reader.states();
    }
  }
  return appearance;
}

// The graphics states of the appearance |stream| and of the forms it
// paints.
const StateFacts& AppearanceStates(Context* context,
                                   RetainPtr<const CPDF_Stream> stream) {
  Appearance* appearance = AppearanceFor(context, std::move(stream));
  if (!appearance->states.has_value()) {
    AppearanceReader reader(context->doc, context->page_resources.Get(),
                            &context->style_work, &context->style_decode,
                            &context->style_lookahead,
                            /*with_style=*/false);
    reader.Read(appearance->stream.Get());
    appearance->states = reader.states();
  }
  return appearance->states.value();
}

bool FourFiniteNumbers(const CPDF_Array* array) {
  if (!array || array->size() != 4) {
    return false;
  }
  for (size_t i = 0; i < 4; ++i) {
    const CPDF_Number* number = ToNumber(array->GetDirectObjectAt(i).Get());
    if (!number || !std::isfinite(number->GetNumber())) {
      return false;
    }
  }
  return true;
}

// Where |point| of the appearance |stream|'s space, its /Matrix applied,
// lies on the page: through the matrix that fits the /BBox under the
// /Matrix onto the annotation's /Rect (ISO 32000-1 12.5.5, algorithm 8.1),
// made as CPDF_Annot makes it to draw the appearance. nullopt when /Rect or
// /BBox is not four finite numbers, either box has no width or height (less
// than the 0.001 under which CFX_Matrix::MatchRect() stops fitting), or a
// value is not finite. The page's /Rotate and the NoRotate flag play no
// part: the point is in user space.
std::optional<CFX_PointF> PointOnPage(const CPDF_Dictionary* annot,
                                      const CPDF_Stream* stream,
                                      const CFX_PointF& point) {
  constexpr float kNoSize = 0.001f;
  RetainPtr<const CPDF_Dictionary> dict = stream->GetDict();
  RetainPtr<const CPDF_Object> rect_object = EntryFor(annot, "Rect");
  RetainPtr<const CPDF_Object> bbox_object = EntryFor(dict.Get(), "BBox");
  const CPDF_Array* rect_array = rect_object ? rect_object->AsArray() : nullptr;
  const CPDF_Array* bbox_array = bbox_object ? bbox_object->AsArray() : nullptr;
  if (!FourFiniteNumbers(rect_array) || !FourFiniteNumbers(bbox_array)) {
    return std::nullopt;
  }
  CFX_FloatRect rect = rect_array->GetRect();
  rect.Normalize();
  const CFX_FloatRect bbox =
      dict->GetMatrixFor("Matrix").TransformRect(bbox_array->GetRect());
  for (const CFX_FloatRect& box : {rect, bbox}) {
    if (!std::isfinite(box.left) || !std::isfinite(box.bottom) ||
        !std::isfinite(box.right) || !std::isfinite(box.top) ||
        !(box.right - box.left >= kNoSize) ||
        !(box.top - box.bottom >= kNoSize)) {
      return std::nullopt;
    }
  }
  CFX_Matrix fit;
  fit.MatchRect(rect, bbox);
  const CFX_PointF on_page = fit.Transform(point);
  if (!std::isfinite(on_page.x) || !std::isfinite(on_page.y)) {
    return std::nullopt;
  }
  return on_page;
}

void AppendColor(std::string* out, const std::vector<float>& color) {
  out->push_back('[');
  for (size_t i = 0; i < color.size(); ++i) {
    if (i > 0) {
      out->push_back(',');
    }
    inkbar::json::AppendShortestNumber(out, color[i]);
  }
  out->push_back(']');
}

// For a free text: ,"appearanceText":{ "fontSize": n, "color": [...],
// "origin": [x, y], "font": "Helvetica", "fontEmbedded": true } when its
// appearance shows text, each key left out when the stream gives none; and
// ,"appearanceStroke":{ "color": [...], "rect": true, "mixed": true } when
// it strokes a path in a colour that can be given; "rect" when the first
// path stroked is one closed rectangle with its sides along the axes.
void AppendAppearanceStyle(std::string* out,
                           Context* context,
                           const CPDF_Dictionary* annot,
                           Budget* budget,
                           bool* cut) {
  if (annot->GetNameFor("Subtype") != "FreeText") {
    return;
  }
  const Appearance* appearance = AppearanceStyle(context, annot);
  if (!appearance) {
    return;
  }
  if (appearance->style_cut) {
    *cut = true;
  }
  if (appearance->text.has_value()) {
    const TextStyle& style = appearance->text.value();
    // The keys and at most seven numbers.
    if (!budget->Take(kItemCost + 7 * 16)) {
      *cut = true;
      return;
    }
    std::string body;
    if (std::isfinite(style.font_size)) {
      AppendNextKey(&body, "fontSize");
      inkbar::json::AppendShortestNumber(&body, style.font_size);
    }
    if (!style.color.empty() && AllFinite(style.color)) {
      AppendNextKey(&body, "color");
      AppendColor(&body, style.color);
    }
    const std::optional<CFX_PointF> origin =
        PointOnPage(annot, appearance->stream.Get(), style.origin);
    if (origin.has_value()) {
      AppendNextKey(&body, "origin");
      body.push_back('[');
      inkbar::json::AppendShortestNumber(&body, origin->x);
      body.push_back(',');
      inkbar::json::AppendShortestNumber(&body, origin->y);
      body.push_back(']');
    }
    if (style.font.has_value()) {
      AppendNextKey(&body, "font");
      AppendFileName(&body, style.font.value(), budget, cut);
    }
    if (style.font_embedded) {
      AppendNextKey(&body, "fontEmbedded");
      body.append("true");
    }
    AppendNextKey(out, "appearanceText");
    out->push_back('{');
    if (!body.empty()) {
      out->append(body, 1, std::string::npos);
    }
    out->push_back('}');
  }
  const StrokeFacts& stroke = appearance->stroke;
  if (stroke.seen && !stroke.color.empty() && AllFinite(stroke.color)) {
    // The keys and at most four numbers.
    if (!budget->Take(kItemCost + 4 * 16)) {
      *cut = true;
      return;
    }
    AppendNextKey(out, "appearanceStroke");
    out->push_back('{');
    AppendKey(out, "color");
    AppendColor(out, stroke.color);
    if (stroke.rect) {
      AppendNextKey(out, "rect");
      out->append("true");
    }
    if (stroke.mixed) {
      AppendNextKey(out, "mixed");
      out->append("true");
    }
    out->push_back('}');
  }
}

// ,"defaultAppearanceFont": the /BaseFont of the font the annotation's own
// /DA names in its first Tf (/AcroForm's /DA when it has none of its own),
// through its /DR, then /AcroForm's.
void AppendDefaultAppearanceFont(std::string* out,
                                 Context* context,
                                 const CPDF_Dictionary* annot,
                                 Budget* budget,
                                 bool* cut) {
  // The font the string |da| names in its first Tf; empty when it names
  // none, and when it is longer than kMaxDefaultAppearanceBytes, which sets
  // |*too_long|: the string is not read then.
  const auto font_of = [](const ByteString& da, bool* too_long) {
    if (da.GetLength() > kMaxDefaultAppearanceBytes) {
      *too_long = true;
      return ByteString();
    }
    std::optional<CPDF_DefaultAppearance::FontNameAndSize> font =
        CPDF_DefaultAppearance(da).GetFont();
    return font.has_value() ? font->name : ByteString();
  };
  ByteString name;
  RetainPtr<const CPDF_Object> da = EntryFor(annot, "DA");
  if (da && da->IsString()) {
    bool too_long = false;
    name = font_of(da->GetString(), &too_long);
    if (too_long) {
      *cut = true;
    }
  } else {
    // /AcroForm's is the same for every annotation: read once a report.
    if (!context->form_da_read) {
      context->form_da_read = true;
      const CPDF_Dictionary* root = context->doc->GetRoot();
      RetainPtr<const CPDF_Object> acro_form =
          root ? EntryFor(root, "AcroForm") : nullptr;
      RetainPtr<const CPDF_Object> form_da =
          acro_form && acro_form->IsDictionary()
              ? EntryFor(acro_form->AsDictionary(), "DA")
              : nullptr;
      if (form_da && form_da->IsString()) {
        context->form_da_font =
            font_of(form_da->GetString(), &context->form_da_long);
      }
    }
    if (context->form_da_long) {
      *cut = true;
    }
    name = context->form_da_font;
  }
  if (name.IsEmpty()) {
    return;
  }
  std::optional<ByteString> base =
      inkbar::report::BaseFontFor(context->doc, annot, name);
  if (base.has_value()) {
    AppendNextKey(out, "defaultAppearanceFont");
    AppendFileName(out, base.value(), budget, cut);
  }
}

// ,"keys":[names] of |annot|'s own keys in PDFium's order (byte order: the
// parser keeps a dictionary sorted by key), at most kMaxKeys of them and as
// many as |budget| allows. Sets |*cut| when there were more.
void AppendKeys(std::string* out,
                const CPDF_Dictionary* annot,
                Budget* budget,
                bool* cut) {
  AppendNextKey(out, "keys");
  out->push_back('[');
  size_t written = 0;
  CPDF_DictionaryLocker locker(annot);
  for (const auto& item : locker) {
    if (written == kMaxKeys) {
      *cut = true;
      break;
    }
    const size_t mark = out->size();
    if (written > 0) {
      out->push_back(',');
    }
    AppendName(out, item.first);
    if (!budget->Take(out->size() - mark)) {
      out->resize(mark);
      *cut = true;
      break;
    }
    ++written;
  }
  out->push_back(']');
}

// ,"richText": /RC as text: a text string as other text strings are written,
// or a stream decoded whole within the text cap (kMaxTextBytes) through the
// bounded decode saved data uses, its bytes then read as a text string's.
// Absent when /RC is neither, or a stream that does not decode within the
// cap; "keys" still lists RC. A stream met once the report's allowance for
// them is spent is left out and cut.
void AppendRichText(std::string* out,
                    Context* context,
                    const CPDF_Dictionary* annot,
                    Budget* budget,
                    bool* cut) {
  RetainPtr<const CPDF_Object> rc = EntryFor(annot, "RC");
  if (!rc) {
    return;
  }
  if (rc->IsString()) {
    AppendNextKey(out, "richText");
    AppendFileText(out, rc->GetString(), kMaxTextBytes, budget, cut);
    return;
  }
  const CPDF_Stream* stream = rc->AsStream();
  if (!stream) {
    return;
  }
  // Charged before it is read: at most kRichTextStoredCharge stored bytes are
  // read and kMaxTextBytes decoded.
  if (context->rich_text_decode < kRichTextStoredCharge + kMaxTextBytes) {
    context->rich_text_decode = 0;
    *cut = true;
    return;
  }
  context->rich_text_decode -=
      std::min(stream->GetRawSize(), kRichTextStoredCharge);
  std::optional<DataVector<uint8_t>> decoded =
      inkbar::report::DecodeWhole(stream, kMaxTextBytes);
  context->rich_text_decode -=
      decoded.has_value() ? decoded->size() : kMaxTextBytes;
  if (!decoded.has_value()) {
    return;
  }
  AppendNextKey(out, "richText");
  AppendFileText(
      out,
      ByteString(ByteStringView(pdfium::span<const uint8_t>(decoded.value()))),
      kMaxTextBytes, budget, cut);
}

// ,"appearanceAlpha":{ "fill": [...], "stroke": [...] },
// ,"appearanceBlend":[...] and ,"appearanceForms":true for an annotation
// whose /AP /N is a stream: the distinct /ca, /CA and /BM values of the
// /ExtGState entries in that stream's own /Resources and of those the
// forms it paints name with gs, each list in ascending or byte order, and
// whether
// its own content paints a form. Read by AppearanceReader with the report's
// appearance work; facts a cap cut, or a form that could not be read within
// the limits, set |*cut|. Each key is absent when it has nothing.
void AppendGraphicsStates(std::string* out,
                          Context* context,
                          const CPDF_Dictionary* annot,
                          Budget* budget,
                          bool* cut) {
  RetainPtr<const CPDF_Object> ap_object = EntryFor(annot, "AP");
  const CPDF_Dictionary* ap = ap_object ? ap_object->AsDictionary() : nullptr;
  RetainPtr<const CPDF_Object> normal = EntryFor(ap, "N");
  const CPDF_Stream* stream = normal ? normal->AsStream() : nullptr;
  if (!stream) {
    return;
  }
  const StateFacts& states =
      AppearanceStates(context, pdfium::WrapRetain(stream));
  if (states.cut) {
    *cut = true;
  }
  const auto append_numbers = [out](const std::set<float>& values) {
    out->push_back('[');
    bool first = true;
    for (const float value : values) {
      if (!first) {
        out->push_back(',');
      }
      first = false;
      inkbar::json::AppendShortestNumber(out, value);
    }
    out->push_back(']');
  };
  if (!states.fill.empty() || !states.stroke.empty()) {
    // The keys and at most 32 numbers.
    if (!budget->Take(kItemCost +
                      (states.fill.size() + states.stroke.size()) * 16)) {
      *cut = true;
      return;
    }
    AppendNextKey(out, "appearanceAlpha");
    out->push_back('{');
    AppendKey(out, "fill");
    append_numbers(states.fill);
    AppendNextKey(out, "stroke");
    append_numbers(states.stroke);
    out->push_back('}');
  }
  if (!states.blend.empty()) {
    if (!budget->Take(kItemCost)) {
      *cut = true;
      return;
    }
    AppendNextKey(out, "appearanceBlend");
    out->push_back('[');
    bool first = true;
    for (const ByteString& name : states.blend) {
      if (!first) {
        out->push_back(',');
      }
      first = false;
      AppendFileName(out, name, budget, cut);
    }
    out->push_back(']');
  }
  if (states.paints_form) {
    if (!budget->Take(kItemCost)) {
      *cut = true;
      return;
    }
    AppendNextKey(out, "appearanceForms");
    out->append("true");
  }
}

// Whether a text string's bytes hold a language escape (ISO 32000-2
// 7.9.2.2), which PDFium's decoding takes out: in UTF-16 with a byte order
// mark, a code unit U+001B; in UTF-8 with one, or in PDFDocEncoding, a byte
// 0x1B. The code that follows is not read.
bool HasLanguageEscape(pdfium::span<const uint8_t> data) {
  const bool big = data.size() >= 2 && data[0] == 0xFE && data[1] == 0xFF;
  const bool little = data.size() >= 2 && data[0] == 0xFF && data[1] == 0xFE;
  if (big || little) {
    for (size_t i = 2; i + 1 < data.size(); i += 2) {
      if ((big && data[i] == 0x00 && data[i + 1] == 0x1B) ||
          (little && data[i] == 0x1B && data[i + 1] == 0x00)) {
        return true;
      }
    }
    return false;
  }
  return std::find(data.begin(), data.end(), uint8_t{0x1B}) != data.end();
}

// ,"textEscapes":[...]: which of the annotation's own text strings /Contents,
// /T, /Subj, /RC and /DS hold a language escape, in that order; absent when
// none does.
void AppendTextEscapes(std::string* out,
                       Context* context,
                       const CPDF_Dictionary* annot,
                       Budget* budget,
                       bool* cut) {
  std::string names;
  for (const char* key : {"Contents", "T", "Subj", "RC", "DS"}) {
    RetainPtr<const CPDF_Object> value = EntryFor(annot, key);
    if (!value || !value->IsString()) {
      continue;
    }
    // The first kMaxTextBytes of a string are scanned, as much as the report
    // writes of any text, and taken from the report's allowance. A longer
    // string with no escape there, and one met once the allowance is spent,
    // cut the entry: an escape may have gone unseen.
    const ByteString bytes = value->GetString();
    const size_t scanned = std::min<size_t>(bytes.GetLength(), kMaxTextBytes);
    if (scanned > context->escape_scan) {
      context->escape_scan = 0;
      *cut = true;
      continue;
    }
    context->escape_scan -= scanned;
    if (!HasLanguageEscape(bytes.unsigned_span().first(scanned))) {
      if (scanned < bytes.GetLength()) {
        *cut = true;
      }
      continue;
    }
    if (!names.empty()) {
      names.push_back(',');
    }
    names.push_back('"');
    names.append(key);
    names.push_back('"');
  }
  if (names.empty()) {
    return;
  }
  if (!budget->Take(kItemCost)) {
    *cut = true;
    return;
  }
  AppendNextKey(out, "textEscapes");
  out->push_back('[');
  out->append(names);
  out->push_back(']');
}

// Writes as much of the entry as |budget| allows, and says "truncated" when
// it cut anything.
void AppendAnnot(std::string* out,
                 size_t index,
                 const CPDF_Dictionary* annot,
                 Context* context,
                 Budget* budget) {
  bool cut = false;
  out->push_back('{');
  AppendKey(out, "index");
  out->append(std::to_string(index));
  AppendNextKey(out, "subtype");
  AppendFileName(out, annot->GetNameFor("Subtype"), budget, &cut);
  if (annot->GetObjNum() != 0) {
    AppendNextKey(out, "objectNumber");
    out->append(std::to_string(annot->GetObjNum()));
    AppendNextKey(out, "generation");
    out->append(std::to_string(annot->GetGenNum()));
  }
  inkbar::report::AppendRect(out, annot);
  AppendNextKey(out, "flags");
  out->append(std::to_string(annot->GetIntegerFor("F")));
  inkbar::report::AppendAppearance(out, annot, budget, &cut);

  for (const auto& [key, name] :
       {std::pair{"QuadPoints", "quads"}, std::pair{"C", "color"},
        std::pair{"IC", "interiorColor"}, std::pair{"L", "line"},
        std::pair{"Vertices", "vertices"}}) {
    AppendNumbersFor(out, annot, key, name, budget, &cut);
  }

  if (const CPDF_Number* opacity = ToNumber(EntryFor(annot, "CA").Get())) {
    AppendNextKey(out, "opacity");
    AppendNumber(out, opacity);
  }
  AppendTextFor(out, annot, "Contents", "contents", budget, &cut);
  AppendTextFor(out, annot, "T", "author", budget, &cut);
  AppendTextFor(out, annot, "CreationDate", "created", budget, &cut);
  AppendTextFor(out, annot, "M", "modified", budget, &cut);
  AppendNameFor(out, annot, "Name", "icon", budget, &cut);
  AppendNameFor(out, annot, "IT", "intent", budget, &cut);
  AppendNameFor(out, annot, "RT", "replyType", budget, &cut);
  if (const CPDF_Number* rotate = ToNumber(EntryFor(annot, "Rotate").Get())) {
    if (rotate->IsInteger() || std::isfinite(rotate->GetNumber())) {
      AppendNextKey(out, "rotate");
      AppendNumber(out, rotate);
    }
  }
  RetainPtr<const CPDF_Object> irt = annot->GetObjectFor("IRT");
  if (irt && irt->IsReference()) {
    AppendNextKey(out, "inReplyTo");
    AppendRef(out, irt.Get());
  }
  RetainPtr<const CPDF_Object> hold;
  if (const CPDF_Array* le = ArrayFor(annot, "LE", &hold)) {
    AppendNextKey(out, "lineEndings");
    inkbar::report::AppendNames(out, le, budget, &cut);
  }
  if (const CPDF_Array* ink = ArrayFor(annot, "InkList", &hold)) {
    AppendNextKey(out, "inkLists");
    out->push_back('[');
    size_t left = kMaxNumbers;
    for (size_t i = 0; i < ink->size(); ++i) {
      if (left == 0 || !budget->Take(kItemCost)) {
        cut = true;
        break;
      }
      if (i > 0) {
        out->push_back(',');
      }
      RetainPtr<const CPDF_Object> path = ink->GetDirectObjectAt(i);
      const CPDF_Array* points = path ? path->AsArray() : nullptr;
      if (!points) {
        out->append("null");
        continue;
      }
      AppendNumbers(out, points, left, budget, &cut);
      left -= std::min(left, points->size());
    }
    out->push_back(']');
  }
  inkbar::report::AppendBorder(out, annot, budget, &cut);
  AppendTextFor(out, annot, "DA", "da", budget, &cut);
  if (const CPDF_Number* q = ToNumber(EntryFor(annot, "Q").Get())) {
    AppendNextKey(out, "q");
    AppendNumber(out, q);
  }
  if (EntryFor(annot, "PMD")) {
    AppendNextKey(out, "pmd");
    out->append("true");
  }
  RetainPtr<const CPDF_Object> parent = annot->GetObjectFor("Parent");
  if (parent && parent->IsReference()) {
    AppendNextKey(out, "parent");
    AppendRef(out, parent.Get());
  }
  if (annot->KeyExist("INKB_Gloss")) {
    AppendNextKey(out, "savedData");
    out->append("true");
  }
  if (annot->KeyExist("Popup")) {
    AppendNextKey(out, "popup");
    out->append("true");
    RetainPtr<const CPDF_Object> popup = annot->GetObjectFor("Popup");
    if (popup && popup->IsReference()) {
      AppendNextKey(out, "popupRef");
      AppendRef(out, popup.Get());
    }
  }
  AppendTextFor(out, annot, "OverlayText", "overlayText", budget, &cut);
  AppendNumbersFor(out, annot, "CL", "callout", budget, &cut);
  AppendNumbersFor(out, annot, "RD", "fringe", budget, &cut);
  AppendNameFor(out, annot, "LE", "lineEnding", budget, &cut);
  AppendDefaultAppearanceFont(out, context, annot, budget, &cut);
  AppendAppearanceStyle(out, context, annot, budget, &cut);
  AppendGraphicsStates(out, context, annot, budget, &cut);
  AppendTextFor(out, annot, "DS", "defaultStyle", budget, &cut);
  AppendTextEscapes(out, context, annot, budget, &cut);
  AppendRichText(out, context, annot, budget, &cut);
  AppendKeys(out, annot, budget, &cut);
  if (cut) {
    AppendNextKey(out, "truncated");
    out->append("true");
  }
  out->push_back('}');
}

// The object numbers of the annotations in |page|'s /Annots.
std::unordered_set<uint32_t> AnnotNumbers(const CPDF_Dictionary* page) {
  std::unordered_set<uint32_t> numbers;
  RetainPtr<const CPDF_Array> annots = page->GetArrayFor("Annots");
  for (size_t i = 0; annots && i < annots->size(); ++i) {
    RetainPtr<const CPDF_Object> entry = annots->GetObjectAt(i);
    const CPDF_Reference* ref = entry ? entry->AsReference() : nullptr;
    if (ref) {
      numbers.insert(ref->GetRefObjNum());
    }
  }
  return numbers;
}

}  // namespace

extern "C" {

char* INK_Annots_Page(FPDF_DOCUMENT doc, int page_index) {
  ScopedFPDFDocumentView view(doc);
  CPDF_Document* pdf = view.Get();
  if (!pdf || page_index < 0 || page_index >= pdf->GetPageCount()) {
    return nullptr;
  }
  RetainPtr<const CPDF_Dictionary> page = pdf->GetPageDictionary(page_index);
  if (!page) {
    return nullptr;
  }
  // Room is kept for the keys that close the report.
  Budget budget(kMaxReportBytes - kClosing);
  bool truncated = false;
  std::string out = "{\"tabs\":";
  RetainPtr<const CPDF_Object> tabs = EntryFor(page.Get(), "Tabs");
  if (tabs && tabs->IsName()) {
    inkbar::report::AppendFileName(&out, tabs->GetString(), &budget,
                                   &truncated);
  } else {
    out.append("null");
  }
  out.append(",\"annots\":[");
  Context context{pdf, PageResources(page.Get()), {}};
  size_t listed = 0;
  RetainPtr<const CPDF_Array> annots = page->GetArrayFor("Annots");
  for (size_t i = 0; annots && i < annots->size(); ++i) {
    // Only a dictionary is an annotation. GetDictAt() would also give a
    // stream's dictionary.
    RetainPtr<const CPDF_Object> entry = annots->GetDirectObjectAt(i);
    const CPDF_Dictionary* annot = entry ? entry->AsDictionary() : nullptr;
    if (!annot) {
      continue;
    }
    if (listed == kMaxAnnots || !budget.Take(kEntryCost)) {
      truncated = true;
      break;
    }
    const size_t mark = out.size();
    if (listed > 0) {
      out.push_back(',');
    }
    AppendAnnot(&out, i, annot, &context, &budget);
    // The budget charges at least what is written; this is a backstop.
    if (out.size() > kMaxReportBytes - kClosing) {
      out.resize(mark);
      truncated = true;
      break;
    }
    ++listed;
    // An entry the budget cut ends the report.
    if (budget.spent()) {
      truncated = true;
      break;
    }
  }
  out.append("],\"truncated\":");
  out.append(Boolean(truncated));
  out.push_back('}');
  return inkbar::report::Copy(out);
}

uint8_t* INK_Annot_SavedData(FPDF_DOCUMENT doc,
                             int page_index,
                             int object_number,
                             int generation,
                             int* out_size) {
  ScopedFPDFDocumentView view(doc);
  CPDF_Document* pdf = view.Get();
  if (!pdf || !out_size || page_index < 0 ||
      page_index >= pdf->GetPageCount() || object_number <= 0 ||
      generation < 0) {
    return nullptr;
  }
  RetainPtr<const CPDF_Dictionary> page = pdf->GetPageDictionary(page_index);
  RetainPtr<const CPDF_Array> annots =
      page ? page->GetArrayFor("Annots") : nullptr;
  for (size_t i = 0; annots && i < annots->size(); ++i) {
    RetainPtr<const CPDF_Object> entry = annots->GetObjectAt(i);
    const CPDF_Reference* ref = entry ? entry->AsReference() : nullptr;
    if (!ref || ref->GetRefObjNum() != static_cast<uint32_t>(object_number)) {
      continue;
    }
    RetainPtr<const CPDF_Dictionary> annot = ToDictionary(ref->GetDirect());
    if (!annot || annot->GetGenNum() != static_cast<uint32_t>(generation)) {
      continue;
    }
    RetainPtr<const CPDF_Stream> stream =
        ToStream(annot->GetDirectObjectFor("INKB_Gloss"));
    if (!stream) {
      return nullptr;
    }
    std::optional<DataVector<uint8_t>> data = inkbar::report::DecodeWhole(
        stream.Get(), inkbar::report::kMaxSavedDataBytes);
    if (!data.has_value()) {
      return nullptr;
    }
    uint8_t* copy =
        static_cast<uint8_t*>(malloc(std::max<size_t>(data->size(), 1)));
    if (!copy) {
      return nullptr;
    }
    if (!data->empty()) {
      memcpy(copy, data->data(), data->size());
    }
    *out_size = static_cast<int>(data->size());
    return copy;
  }
  return nullptr;
}

char* INK_Struct_Order(FPDF_DOCUMENT doc, int page_index) {
  ScopedFPDFDocumentView view(doc);
  CPDF_Document* pdf = view.Get();
  if (!pdf || page_index < 0 || page_index >= pdf->GetPageCount()) {
    return nullptr;
  }
  RetainPtr<const CPDF_Dictionary> page = pdf->GetPageDictionary(page_index);
  if (!page) {
    return nullptr;
  }
  const std::unordered_set<uint32_t> on_page = AnnotNumbers(page.Get());
  std::string out = "{\"order\":[";
  bool truncated = false;
  std::unordered_set<uint32_t> listed;
  std::set<const CPDF_Object*> seen;
  size_t read = 0;
  const CPDF_Dictionary* root = pdf->GetRoot();
  RetainPtr<const CPDF_Dictionary> tree =
      root ? root->GetDictFor("StructTreeRoot") : nullptr;
  // Depth first, /K in order: kids are pushed last first.
  std::vector<std::pair<RetainPtr<const CPDF_Object>, int>> stack;
  if (tree) {
    RetainPtr<const CPDF_Object> k = tree->GetObjectFor("K");
    if (k) {
      stack.emplace_back(std::move(k), 0);
    }
  }
  while (!stack.empty() && !truncated) {
    RetainPtr<const CPDF_Object> object = stack.back().first->GetDirect();
    const int depth = stack.back().second;
    stack.pop_back();
    if (!object || !(object->IsArray() || object->IsDictionary()) ||
        !seen.insert(object.Get()).second) {
      continue;
    }
    if (++read > kMaxStructObjects) {
      truncated = true;
      break;
    }
    if (const CPDF_Array* kids = object->AsArray()) {
      for (size_t i = kids->size(); i > 0; --i) {
        RetainPtr<const CPDF_Object> kid = kids->GetObjectAt(i - 1);
        if (kid) {
          stack.emplace_back(std::move(kid), depth);
        }
      }
      continue;
    }
    const CPDF_Dictionary* dict = object->AsDictionary();
    if (dict->GetNameFor("Type") == "OBJR") {
      RetainPtr<const CPDF_Object> obj = dict->GetObjectFor("Obj");
      const CPDF_Reference* ref = obj ? obj->AsReference() : nullptr;
      const uint32_t number = ref ? ref->GetRefObjNum() : 0;
      if (number != 0 && on_page.count(number) &&
          listed.insert(number).second) {
        if (listed.size() > 1) {
          out.push_back(',');
        }
        out.append(std::to_string(number));
      }
      continue;
    }
    RetainPtr<const CPDF_Object> k = dict->GetObjectFor("K");
    if (!k) {
      continue;
    }
    if (depth + 1 > inkbar::report::kMaxDepth) {
      truncated = true;
      break;
    }
    stack.emplace_back(std::move(k), depth + 1);
  }
  out.append("],\"truncated\":");
  out.append(Boolean(truncated));
  out.push_back('}');
  return inkbar::report::Copy(out);
}

int INK_Annot_Draw(FPDF_BITMAP bitmap,
                   FPDF_PAGE page,
                   int annot_index,
                   const char* state,
                   const float* matrix) {
  if (!bitmap || !page || annot_index < 0) {
    return 0;
  }
  {
    ScopedFPDFPageView view(page);
    if (!view || view.Get()->GetRenderContext()) {
      return 0;
    }
  }
  {
    // A popup is not drawn: an open one with no appearance would get one
    // written into the file (CPDF_Annot::GenerateAPIfNeeded).
    ScopedFPDFPageView view(page);
    RetainPtr<const CPDF_Array> annots = view.Get()->GetAnnotsArray();
    RetainPtr<const CPDF_Dictionary> dict =
        annots && static_cast<size_t>(annot_index) < annots->size()
            ? ToDictionary(annots->GetDirectObjectAt(annot_index))
            : nullptr;
    // Read as CPDF_Annot reads it: a name or a string.
    if (!dict || dict->GetByteStringFor("Subtype") == "Popup") {
      return 0;
    }
  }
  // FPDFPage_GetAnnot takes only a dictionary, as the reports do.
  FPDF_ANNOTATION annot = FPDFPage_GetAnnot(page, annot_index);
  if (!annot) {
    return 0;
  }
  FS_MATRIX m;
  if (matrix) {
    m.a = matrix[0];
    m.b = matrix[1];
    m.c = matrix[2];
    m.d = matrix[3];
    m.e = matrix[4];
    m.f = matrix[5];
  }
  const FPDF_BOOL drew = EPDF_RenderAnnotBitmap(
      bitmap, page, annot, FPDF_ANNOT_APPEARANCEMODE_NORMAL, state,
      matrix ? &m : nullptr, 0);
  FPDFPage_CloseAnnot(annot);
  return drew ? 1 : 0;
}

}  // extern "C"
