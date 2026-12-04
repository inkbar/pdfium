// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Edward Coleridge Smith
//
// See annots.h. The reports read dictionaries directly, and a free text's
// appearance stream with PDFium's content tokenizer (CPDF_StreamParser),
// which loads no font; the draw goes through EPDF_RenderAnnotBitmap, which
// draws without writing.

#include "inkbar/annots.h"

#include <stdlib.h>
#include <string.h>

#include <algorithm>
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
#include "core/fpdfapi/page/cpdf_streamparser.h"
#include "core/fpdfapi/parser/cpdf_array.h"
#include "core/fpdfapi/parser/cpdf_dictionary.h"
#include "core/fpdfapi/parser/cpdf_document.h"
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

// The deepest the forms an appearance paints are followed.
constexpr int kMaxFormDepth = 64;
// The most graphics states q may hold saved at once over the whole walk of
// one appearance, the forms it paints included; a real appearance nests a
// handful. Past it the walk stops and gives no style.
constexpr size_t kMaxSavedStates = 1024;
// The work one report may spend reading free text appearances: a unit for
// each token, 1,024 for each form stream read, and one for each 64 bytes
// stored. A real appearance takes a few hundred; once a report has spent
// it, the free texts after it get no "appearanceText".
constexpr size_t kMaxStyleWork = 16 * 1024 * 1024;
constexpr size_t kFormWork = 1024;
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
// The most /ExtGState entries read for one appearance, and the most distinct
// values given in each of "appearanceAlpha"'s lists and "appearanceBlend".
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
// scaled to the stream's space (not finite when none) and the fill colour's
// components (empty when none can be given).
struct TextStyle {
  float font_size = NAN;
  std::vector<float> color;
};

// What the annotations of one report share: the document, the page's
// resources, and each appearance stream's text style, read once a report.
struct Context {
  CPDF_Document* doc;
  RetainPtr<const CPDF_Dictionary> page_resources;
  std::map<const CPDF_Stream*,
           std::pair<RetainPtr<const CPDF_Stream>, std::optional<TextStyle>>>
      styles;
  // What is left of kMaxStyleWork and of kMaxStyleDecodeBytes.
  size_t style_work = kMaxStyleWork;
  size_t style_decode = kMaxStyleDecodeBytes;
  // What is left of kMaxRichTextDecodeBytes.
  size_t rich_text_decode = kMaxRichTextDecodeBytes;
};

// The page's /Resources, from it or the nearest /Parent that has them, as
// CPDF_Page finds them.
RetainPtr<const CPDF_Dictionary> PageResources(const CPDF_Dictionary* page) {
  std::set<const CPDF_Dictionary*> seen;
  RetainPtr<const CPDF_Dictionary> level = pdfium::WrapRetain(page);
  for (int depth = 0; level && depth <= inkbar::report::kMaxDepth &&
                      seen.insert(level.Get()).second;
       ++depth) {
    if (RetainPtr<const CPDF_Dictionary> resources =
            level->GetDictFor("Resources")) {
      return resources;
    }
    level = level->GetDictFor("Parent");
  }
  return nullptr;
}

// The part of the graphics state the text style depends on, saved and
// restored with it by q and Q as PDFium's content parser does.
struct StyleState {
  CFX_Matrix ctm;
  CFX_Matrix text_matrix;
  bool has_font = false;
  float font_size = 0;
  // The fill colour's components; empty when they cannot be given.
  std::vector<float> fill = {0.0f};
  // Whether sc and scn set components of a gray, RGB or CMYK space.
  bool plain_space = true;
};

struct Operand {
  bool is_number = false;
  float number = 0;
  // A name, decoded; or for any other object, the object.
  ByteString name;
  RetainPtr<const CPDF_Object> object;
};

// Reads a free text's appearance stream for the style of the first text it
// shows, with PDFium's content tokenizer and nothing else: no font is loaded
// and nothing is kept on the document. It follows q and Q, cm, BT, Tm, Tf,
// the fill colour operators (g, rg, k, cs, sc, scn) and Do of a form, whose
// /Matrix and resources it applies as PDFium does, and stops at the first
// operator that shows text (Tj, ', " with a string that is not empty, TJ with
// a string) once a Tf has set a font. An inline image is stepped over by
// its bytes. The walk takes its work from |*work|, and stops with no style
// once that is spent or kMaxSavedStates states are saved.
class StyleReader {
 public:
  StyleReader(const CPDF_Dictionary* page_resources,
              size_t* work,
              size_t* decode)
      : page_resources_(page_resources), work_(work), decode_(decode) {}

  std::optional<TextStyle> Read(const CPDF_Stream* stream) {
    std::optional<TextStyle> style;
    ReadForm(stream, nullptr, StyleState(), 0, &style);
    if (stopped_) {
      return std::nullopt;
    }
    return style;
  }

  // Whether |stream|'s own content paints a form XObject with Do, the form
  // not entered: its operators read with the same tokenizer, caps and work
  // as a style walk. When its XObject resources (its own, else the page's,
  // as it is drawn) hold no form among at most kMaxGraphicsStates entries,
  // the content is not read. nullopt when it had to be read and could not
  // be within those limits.
  std::optional<bool> PaintsForm(const CPDF_Stream* stream) {
    RetainPtr<const CPDF_Dictionary> own =
        stream->GetDict()->GetDictFor("Resources");
    const CPDF_Dictionary* resources = CPDF_Form::ChooseResourcesDict(
        own.Get(), nullptr, page_resources_);
    RetainPtr<const CPDF_Dictionary> xobjects =
        CPDF_Form::ChooseResourcesOfType(resources, page_resources_, "XObject");
    const auto is_form = [](RetainPtr<const CPDF_Object> object) {
      const CPDF_Stream* form = object ? object->AsStream() : nullptr;
      return form && form->GetDict()->GetNameFor("Subtype") == "Form";
    };
    if (!xobjects) {
      return false;
    }
    {
      size_t read = 0;
      bool any = false;
      CPDF_DictionaryLocker locker(xobjects);
      for (const auto& item : locker) {
        if (read++ == kMaxGraphicsStates || is_form(xobjects->GetDirectObjectFor(
                                                 item.first.AsStringView()))) {
          any = true;
          break;
        }
      }
      if (!any) {
        return false;
      }
    }
    const size_t stored = stream->GetRawSize();
    if (stored > kMaxAppearanceStoredBytes || !Work(kFormWork) ||
        !Work(stored / 64)) {
      return std::nullopt;
    }
    std::optional<DataVector<uint8_t>> decoded = inkbar::report::DecodeWhole(
        stream, std::min(kMaxAppearanceBytes, *decode_));
    if (!decoded.has_value()) {
      return std::nullopt;
    }
    *decode_ -= decoded->size();
    const pdfium::span<const uint8_t> data = decoded.value();
    CPDF_StreamParser parser(data);
    ByteString name;
    bool has_name = false;
    while (true) {
      const CPDF_StreamParser::ElementType type = parser.ParseNextElement();
      if (type == CPDF_StreamParser::ElementType::kEndOfData) {
        return false;
      }
      if (!Work(1)) {
        return std::nullopt;
      }
      if (type != CPDF_StreamParser::ElementType::kKeyword) {
        has_name = type == CPDF_StreamParser::ElementType::kName;
        if (has_name) {
          name = PDF_NameDecode(parser.GetWord().Substr(1));
        }
        continue;
      }
      const ByteStringView op = parser.GetWord();
      if (op == "Do" && has_name &&
          is_form(xobjects->GetDirectObjectFor(name.AsStringView()))) {
        return true;
      }
      if (op == "BI" && !SkipInlineImage(&parser, data)) {
        return std::nullopt;
      }
      has_name = false;
    }
  }

 private:
  // Takes |units| of work; false, and the walk stopped, once it is spent.
  // A walk stopped for another reason takes nothing and leaves what the
  // report has left for later free texts.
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

  // Steps over an inline image after its BI: its dictionary up to ID, then
  // its data up to an EI between white space (or the end), found by its
  // bytes. Its colour space is not looked up.
  bool SkipInlineImage(CPDF_StreamParser* parser,
                       pdfium::span<const uint8_t> data) {
    while (true) {
      const CPDF_StreamParser::ElementType type = parser->ParseNextElement();
      if (!Work(1)) {
        return false;
      }
      if (type == CPDF_StreamParser::ElementType::kEndOfData) {
        return true;
      }
      if (type == CPDF_StreamParser::ElementType::kKeyword &&
          parser->GetWord() == "ID") {
        break;
      }
    }
    const auto white = [&data](size_t i) {
      return PDFCharIsWhitespace(data[i]);
    };
    size_t i = parser->GetPos();
    // The one white space byte after ID.
    if (i < data.size() && white(i)) {
      ++i;
    }
    for (; i + 1 < data.size(); ++i) {
      if (data[i] == 'E' && data[i + 1] == 'I' && (i == 0 || white(i - 1)) &&
          (i + 2 == data.size() || white(i + 2))) {
        parser->SetPos(static_cast<uint32_t>(i + 2));
        return true;
      }
    }
    parser->SetPos(static_cast<uint32_t>(data.size()));
    return true;
  }

  // Reads one form with |state| as it stands where it is painted; returns
  // whether it found text, and then sets |*style|.
  bool ReadForm(const CPDF_Stream* stream,
                const CPDF_Dictionary* parent_resources,
                StyleState state,
                int depth,
                std::optional<TextStyle>* style) {
    if (stopped_ || depth > kMaxFormDepth || !chain_.insert(stream).second ||
        !Work(kFormWork)) {
      return false;
    }
    const bool found =
        ReadContent(stream, parent_resources, std::move(state), depth, style);
    chain_.erase(stream);
    return found;
  }

  bool ReadContent(const CPDF_Stream* stream,
                   const CPDF_Dictionary* parent_resources,
                   StyleState state,
                   int depth,
                   std::optional<TextStyle>* style) {
    RetainPtr<const CPDF_Dictionary> dict = stream->GetDict();
    RetainPtr<const CPDF_Dictionary> own = dict->GetDictFor("Resources");
    const CPDF_Dictionary* resources = CPDF_Form::ChooseResourcesDict(
        own.Get(), parent_resources, page_resources_);
    // A form's content starts at its /Matrix, then the CTM it is painted
    // with; the text matrix starts afresh.
    state.ctm = dict->GetMatrixFor("Matrix") * state.ctm;
    state.text_matrix = CFX_Matrix();
    // Charged and bounded before anything is decoded: a stream stored or
    // decoding past its cap, or past what the report may still decode, stops
    // the walk.
    const size_t stored = stream->GetRawSize();
    if (stored > kMaxAppearanceStoredBytes || !Work(stored / 64)) {
      stopped_ = true;
      return false;
    }
    std::optional<DataVector<uint8_t>> decoded = inkbar::report::DecodeWhole(
        stream, std::min(kMaxAppearanceBytes, *decode_));
    if (!decoded.has_value()) {
      stopped_ = true;
      return false;
    }
    *decode_ -= decoded->size();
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
    const auto number = [&operands](size_t from_end) {
      return from_end < operands.size() &&
                     operands[operands.size() - 1 - from_end].is_number
                 ? operands[operands.size() - 1 - from_end].number
                 : 0.0f;
    };
    const auto matrix = [&number]() {
      return CFX_Matrix(number(5), number(4), number(3), number(2), number(1),
                        number(0));
    };
    while (true) {
      const CPDF_StreamParser::ElementType type = parser.ParseNextElement();
      if (type == CPDF_StreamParser::ElementType::kEndOfData || !Work(1)) {
        return false;
      }
      if (type != CPDF_StreamParser::ElementType::kKeyword) {
        if (operands.size() == kMaxOperands) {
          operands.erase(operands.begin());
        }
        Operand operand;
        if (type == CPDF_StreamParser::ElementType::kNumber) {
          operand.is_number = true;
          operand.number = FX_Number(parser.GetWord()).GetFloat();
        } else if (type == CPDF_StreamParser::ElementType::kName) {
          operand.name = PDF_NameDecode(parser.GetWord().Substr(1));
        } else {
          operand.object = parser.GetObject();
        }
        operands.push_back(std::move(operand));
        continue;
      }
      const ByteString op(parser.GetWord());
      const Operand* last = operands.empty() ? nullptr : &operands.back();
      if (op == "q") {
        if (saved_held_ == kMaxSavedStates) {
          stopped_ = true;
          return false;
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
      } else if (op == "BT") {
        state.text_matrix = CFX_Matrix();
      } else if (op == "Tm") {
        state.text_matrix = matrix();
      } else if (op == "Tf") {
        state.has_font = true;
        state.font_size = number(0);
      } else if (op == "g" || op == "rg" || op == "k") {
        const size_t count = op == "g" ? 1 : op == "rg" ? 3 : 4;
        state.fill.clear();
        for (size_t i = count; i > 0; --i) {
          state.fill.push_back(number(i - 1));
        }
        state.plain_space = true;
      } else if (op == "cs") {
        SetFillSpace(resources, last ? last->name : ByteString(), &state);
      } else if (op == "sc" || op == "scn") {
        const bool all_numbers =
            std::all_of(operands.begin(), operands.end(),
                        [](const Operand& o) { return o.is_number; });
        const size_t count = operands.size();
        state.fill.clear();
        if (state.plain_space && all_numbers &&
            (count == 1 || count == 3 || count == 4)) {
          for (const Operand& o : operands) {
            state.fill.push_back(o.number);
          }
        }
      } else if (op == "Do") {
        RetainPtr<const CPDF_Dictionary> xobjects =
            CPDF_Form::ChooseResourcesOfType(resources, page_resources_,
                                             "XObject");
        RetainPtr<const CPDF_Stream> form =
            xobjects && last && !last->is_number && !last->object
                ? ToStream(xobjects->GetDirectObjectFor(
                      last->name.AsStringView()))
                : nullptr;
        if (form && form->GetDict()->GetNameFor("Subtype") == "Form" &&
            ReadForm(form.Get(), resources, state, depth + 1, style)) {
          return true;
        }
        if (stopped_) {
          return false;
        }
      } else if (op == "BI") {
        if (!SkipInlineImage(&parser, data)) {
          return false;
        }
      } else if ((op == "Tj" || op == "'" || op == "\"" || op == "TJ") &&
                 state.has_font && Shows(op, last)) {
        style->emplace();
        (*style)->font_size =
            state.font_size * (state.text_matrix * state.ctm).GetYUnit();
        (*style)->color = state.fill;
        return true;
      }
      operands.clear();
    }
  }

  // Whether the text operator |op| with its last operand |last| makes PDFium
  // add a text object: a string that is not empty, or for TJ an array that
  // holds a string.
  static bool Shows(const ByteString& op, const Operand* last) {
    const CPDF_Object* object = last ? last->object.Get() : nullptr;
    if (!object) {
      return false;
    }
    if (op != "TJ") {
      return object->IsString() && !object->GetString().IsEmpty();
    }
    const CPDF_Array* array = object->AsArray();
    for (size_t i = 0; array && i < array->size(); ++i) {
      RetainPtr<const CPDF_Object> entry = array->GetDirectObjectAt(i);
      if (entry && entry->IsString()) {
        return true;
      }
    }
    return false;
  }

  // cs: the fill space |name| and its initial colour. A device, calibrated
  // or ICC based gray, RGB or CMYK space takes components; any other leaves
  // the colour unknown.
  void SetFillSpace(const CPDF_Dictionary* resources,
                    const ByteString& name,
                    StyleState* state) {
    state->fill.clear();
    state->plain_space = false;
    size_t components = 0;
    if (name == "DeviceGray" || name == "G") {
      components = 1;
    } else if (name == "DeviceRGB" || name == "RGB") {
      components = 3;
    } else if (name == "DeviceCMYK" || name == "CMYK") {
      components = 4;
    } else {
      RetainPtr<const CPDF_Dictionary> spaces =
          CPDF_Form::ChooseResourcesOfType(resources, page_resources_,
                                           "ColorSpace");
      RetainPtr<const CPDF_Array> space =
          spaces ? ToArray(spaces->GetDirectObjectFor(name.AsStringView()))
                 : nullptr;
      const ByteString family = space ? space->GetByteStringAt(0) : "";
      if (family == "CalGray") {
        components = 1;
      } else if (family == "CalRGB") {
        components = 3;
      } else if (family == "ICCBased") {
        RetainPtr<const CPDF_Stream> profile = ToStream(space->GetDirectObjectAt(1));
        const int n = profile ? profile->GetDict()->GetIntegerFor("N") : 0;
        if (n == 1 || n == 3 || n == 4) {
          components = n;
        }
      }
    }
    if (components == 0) {
      return;
    }
    state->plain_space = true;
    // The initial colour: black, which is 1 in K for CMYK.
    state->fill.assign(components, 0.0f);
    if (components == 4) {
      state->fill[3] = 1.0f;
    }
  }

  const CPDF_Dictionary* const page_resources_;
  size_t* const work_;
  size_t* const decode_;
  // The states q holds saved over the whole walk.
  size_t saved_held_ = 0;
  // The work or the saved states ran out: no style is given.
  bool stopped_ = false;
  // The forms being read, outermost first, so a form that paints itself
  // stops.
  std::set<const CPDF_Stream*> chain_;
};

// The text style of |annot|'s normal appearance, as CPDF_Annot chooses it
// (/AP /N, or its state under /AS), read with the page's resources as the
// fallback, as it is drawn; nullopt when it has none or shows no text.
const std::optional<TextStyle>& AppearanceStyle(Context* context,
                                                const CPDF_Dictionary* annot) {
  static const std::optional<TextStyle> kNone;
  RetainPtr<CPDF_Stream> stream =
      GetAnnotAP(annot, CPDF_Annot::AppearanceMode::kNormal);
  if (!stream) {
    return kNone;
  }
  const auto known = context->styles.find(stream.Get());
  if (known != context->styles.end()) {
    return known->second.second;
  }
  std::optional<TextStyle> style =
      StyleReader(context->page_resources.Get(), &context->style_work,
                  &context->style_decode)
          .Read(stream.Get());
  const CPDF_Stream* key = stream.Get();
  return context->styles
      .emplace(key, std::make_pair(RetainPtr<const CPDF_Stream>(std::move(stream)),
                                   std::move(style)))
      .first->second.second;
}

// ,"appearanceText":{ "fontSize": n, "color": [...] } for a free text whose
// appearance shows text; each key left out when the stream gives none.
void AppendAppearanceText(std::string* out,
                          Context* context,
                          const CPDF_Dictionary* annot,
                          Budget* budget,
                          bool* cut) {
  if (annot->GetNameFor("Subtype") != "FreeText") {
    return;
  }
  const std::optional<TextStyle>& style = AppearanceStyle(context, annot);
  if (!style.has_value()) {
    return;
  }
  // The keys and at most five numbers.
  if (!budget->Take(kItemCost + 5 * 16)) {
    *cut = true;
    return;
  }
  std::string body;
  if (std::isfinite(style->font_size)) {
    AppendNextKey(&body, "fontSize");
    inkbar::json::AppendShortestNumber(&body, style->font_size);
  }
  if (!style->color.empty()) {
    AppendNextKey(&body, "color");
    body.push_back('[');
    for (size_t i = 0; i < style->color.size(); ++i) {
      if (i > 0) {
        body.push_back(',');
      }
      inkbar::json::AppendShortestNumber(&body, style->color[i]);
    }
    body.push_back(']');
  }
  AppendNextKey(out, "appearanceText");
  out->push_back('{');
  if (!body.empty()) {
    out->append(body, 1, std::string::npos);
  }
  out->push_back('}');
}

// ,"defaultAppearanceFont": the /BaseFont of the font the annotation's own
// /DA names in its first Tf (/AcroForm's /DA when it has none of its own),
// through its /DR, then /AcroForm's.
void AppendDefaultAppearanceFont(std::string* out,
                                 CPDF_Document* doc,
                                 const CPDF_Dictionary* annot,
                                 Budget* budget,
                                 bool* cut) {
  RetainPtr<const CPDF_Object> da = EntryFor(annot, "DA");
  if (!da || !da->IsString()) {
    const CPDF_Dictionary* root = doc->GetRoot();
    RetainPtr<const CPDF_Object> acro_form =
        root ? EntryFor(root, "AcroForm") : nullptr;
    da = acro_form && acro_form->IsDictionary()
             ? EntryFor(acro_form->AsDictionary(), "DA")
             : nullptr;
    if (!da || !da->IsString()) {
      return;
    }
  }
  std::optional<CPDF_DefaultAppearance::FontNameAndSize> font =
      CPDF_DefaultAppearance(da->GetString()).GetFont();
  if (!font.has_value() || font->name.IsEmpty()) {
    return;
  }
  std::optional<ByteString> base =
      inkbar::report::BaseFontFor(doc, annot, font->name);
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

// ,"appearanceAlpha":{ "fill": [...], "stroke": [...] } and
// ,"appearanceBlend":[...]: the distinct /ca, /CA and /BM values of the
// /ExtGState dictionaries in the own /Resources of the annotation's /AP /N
// when that is a stream, each list in ascending or byte order. Forms the
// appearance paints are not entered, and no content is parsed. At most
// kMaxGraphicsStates entries are read and kMaxStateValues values kept in each
// list; past either |*cut| is set. Each key is absent when it has nothing.
void AppendGraphicsStates(std::string* out,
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
  RetainPtr<const CPDF_Dictionary> stream_dict = stream->GetDict();
  RetainPtr<const CPDF_Object> resources_object =
      EntryFor(stream_dict.Get(), "Resources");
  const CPDF_Dictionary* resources =
      resources_object ? resources_object->AsDictionary() : nullptr;
  RetainPtr<const CPDF_Object> states_object =
      EntryFor(resources, "ExtGState");
  const CPDF_Dictionary* states =
      states_object ? states_object->AsDictionary() : nullptr;
  if (!states) {
    return;
  }
  std::set<float> fill;
  std::set<float> stroke;
  std::set<ByteString> blend;
  const auto add_number = [cut](std::set<float>* values,
                                const CPDF_Object* object) {
    const CPDF_Number* number = ToNumber(object);
    if (!number || !std::isfinite(number->GetNumber())) {
      return;
    }
    if (values->size() == kMaxStateValues &&
        !values->count(number->GetNumber())) {
      *cut = true;
      return;
    }
    values->insert(number->GetNumber());
  };
  size_t read = 0;
  CPDF_DictionaryLocker locker(states);
  for (const auto& item : locker) {
    if (read == kMaxGraphicsStates) {
      *cut = true;
      break;
    }
    ++read;
    RetainPtr<const CPDF_Object> state_object =
        item.second ? item.second->GetDirect() : nullptr;
    const CPDF_Dictionary* state =
        state_object ? state_object->AsDictionary() : nullptr;
    if (!state) {
      continue;
    }
    add_number(&fill, EntryFor(state, "ca").Get());
    add_number(&stroke, EntryFor(state, "CA").Get());
    RetainPtr<const CPDF_Object> bm = EntryFor(state, "BM");
    if (bm && bm->IsArray()) {
      bm = bm->AsArray()->GetDirectObjectAt(0);
    }
    if (bm && bm->IsName()) {
      if (blend.size() == kMaxStateValues && !blend.count(bm->GetString())) {
        *cut = true;
      } else {
        blend.insert(bm->GetString());
      }
    }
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
  if (!fill.empty() || !stroke.empty()) {
    // The keys and at most 32 numbers.
    if (!budget->Take(kItemCost + (fill.size() + stroke.size()) * 16)) {
      *cut = true;
      return;
    }
    AppendNextKey(out, "appearanceAlpha");
    out->push_back('{');
    AppendKey(out, "fill");
    append_numbers(fill);
    AppendNextKey(out, "stroke");
    append_numbers(stroke);
    out->push_back('}');
  }
  if (!blend.empty()) {
    if (!budget->Take(kItemCost)) {
      *cut = true;
      return;
    }
    AppendNextKey(out, "appearanceBlend");
    out->push_back('[');
    bool first = true;
    for (const ByteString& name : blend) {
      if (!first) {
        out->push_back(',');
      }
      first = false;
      AppendFileName(out, name, budget, cut);
    }
    out->push_back(']');
  }
}

// ,"appearanceForms":true when the stream "appearanceAlpha" and
// "appearanceBlend" are read from paints a form XObject with Do, so those
// facts may not cover every graphics state the appearance uses. Read by
// StyleReader::PaintsForm with the report's style work; a stream it could
// not read within its limits sets |*cut|.
void AppendAppearanceForms(std::string* out,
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
  const std::optional<bool> paints =
      StyleReader(context->page_resources.Get(), &context->style_work,
                  &context->style_decode)
          .PaintsForm(stream);
  if (!paints.has_value()) {
    *cut = true;
    return;
  }
  if (!paints.value()) {
    return;
  }
  if (!budget->Take(kItemCost)) {
    *cut = true;
    return;
  }
  AppendNextKey(out, "appearanceForms");
  out->append("true");
}

// Whether a text string's bytes hold a language escape (ISO 32000-2
// 7.9.2.2), which PDFium's decoding takes out: in UTF-16 with a byte order
// mark, a code unit U+001B; in UTF-8 with one, or in PDFDocEncoding, a byte
// 0x1B. The code that follows is not read.
bool HasLanguageEscape(const ByteString& bytes) {
  const pdfium::span<const uint8_t> data = bytes.unsigned_span();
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
                       const CPDF_Dictionary* annot,
                       Budget* budget,
                       bool* cut) {
  std::string names;
  for (const char* key : {"Contents", "T", "Subj", "RC", "DS"}) {
    RetainPtr<const CPDF_Object> value = EntryFor(annot, key);
    if (!value || !value->IsString() ||
        !HasLanguageEscape(value->GetString())) {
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
  AppendDefaultAppearanceFont(out, context->doc, annot, budget, &cut);
  AppendAppearanceText(out, context, annot, budget, &cut);
  AppendGraphicsStates(out, annot, budget, &cut);
  AppendAppearanceForms(out, context, annot, budget, &cut);
  AppendTextFor(out, annot, "DS", "defaultStyle", budget, &cut);
  AppendTextEscapes(out, annot, budget, &cut);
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
