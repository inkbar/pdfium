// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Edward Coleridge Smith
//
// See annots.h. The reports read dictionaries directly, and a free text's
// appearance stream through PDFium's parsed objects of it (CPDF_Form); the
// draw goes through EPDF_RenderAnnotBitmap, which draws without writing.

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

#include "core/fpdfapi/page/cpdf_color.h"
#include "core/fpdfapi/page/cpdf_colorspace.h"
#include "core/fpdfapi/page/cpdf_colorstate.h"
#include "core/fpdfapi/page/cpdf_form.h"
#include "core/fpdfapi/page/cpdf_formobject.h"
#include "core/fpdfapi/page/cpdf_page.h"
#include "core/fpdfapi/page/cpdf_textobject.h"
#include "core/fpdfapi/parser/cpdf_array.h"
#include "core/fpdfapi/parser/cpdf_dictionary.h"
#include "core/fpdfapi/parser/cpdf_document.h"
#include "core/fpdfapi/parser/cpdf_number.h"
#include "core/fpdfapi/parser/cpdf_object.h"
#include "core/fpdfapi/parser/cpdf_reference.h"
#include "core/fpdfapi/parser/cpdf_stream.h"
#include "core/fpdfdoc/cpdf_annot.h"
#include "core/fpdfdoc/cpdf_defaultappearance.h"
#include "core/fxcrt/fx_coordinates.h"
#include "core/fxcrt/retain_ptr.h"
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

// The deepest a walk of the forms an appearance paints goes.
constexpr int kMaxFormDepth = 64;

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

// The first text object |holder| shows, in its objects' order and the forms
// they paint depth first, with in |*to_top| the matrix from its text space to
// the outermost form's space: its text matrix (/Tm, the CTM and the form's
// own /Matrix), then |above|, the matrices of the forms that paint it.
const CPDF_TextObject* FirstText(const CPDF_PageObjectHolder* holder,
                                 const CFX_Matrix& above,
                                 int depth,
                                 CFX_Matrix* to_top) {
  for (size_t i = 0; i < holder->GetPageObjectCount(); ++i) {
    const CPDF_PageObject* object = holder->GetPageObjectByIndex(i);
    if (!object) {
      continue;
    }
    if (const CPDF_TextObject* text = object->AsText()) {
      *to_top = text->GetTextMatrix() * above;
      return text;
    }
    const CPDF_FormObject* form = object->AsForm();
    if (form && form->form() && depth < kMaxFormDepth) {
      if (const CPDF_TextObject* text = FirstText(
              form->form(), form->form_matrix() * above, depth + 1, to_top)) {
        return text;
      }
    }
  }
  return nullptr;
}

// The components of a fill colour in a gray, RGB or CMYK space (device,
// calibrated or ICC based), empty for any other. A stream that sets no fill
// colour fills with the initial one, DeviceGray 0, which PDFium keeps as no
// colour and draws black.
std::vector<float> FillComponents(const CPDF_TextObject* text) {
  const CPDF_Color* fill = text->color_state().GetFillColor();
  if (!fill || (fill->IsNull() && !fill->GetColorSpace())) {
    return {0.0f};
  }
  if (fill->IsNull() || fill->IsPattern() || !fill->GetColorSpace()) {
    return {};
  }
  switch (fill->GetColorSpace()->GetFamily()) {
    case CPDF_ColorSpace::Family::kDeviceGray:
    case CPDF_ColorSpace::Family::kDeviceRGB:
    case CPDF_ColorSpace::Family::kDeviceCMYK:
    case CPDF_ColorSpace::Family::kCalGray:
    case CPDF_ColorSpace::Family::kCalRGB:
    case CPDF_ColorSpace::Family::kICCBased:
      break;
    default:
      return {};
  }
  pdfium::span<const float> components = fill->GetRawNonPatternComps();
  if (components.size() != 1 && components.size() != 3 &&
      components.size() != 4) {
    return {};
  }
  return std::vector<float>(components.begin(), components.end());
}

// The text style of |annot|'s normal appearance, as CPDF_Annot chooses it
// (/AP /N, or its state under /AS), parsed with the page's resources as a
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
  const CPDF_Stream* key = stream.Get();
  RetainPtr<const CPDF_Stream> hold = stream;
  std::optional<TextStyle> style;
  {
    // The form only reads its stream and the resources; it takes mutable
    // ones for its type.
    CPDF_Form form(context->doc,
                   pdfium::WrapRetain(const_cast<CPDF_Dictionary*>(
                       context->page_resources.Get())),
                   std::move(stream));
    form.ParseContent();
    CFX_Matrix to_top;
    if (const CPDF_TextObject* text =
            FirstText(&form, CFX_Matrix(), 0, &to_top)) {
      style.emplace();
      style->font_size = text->GetFontSize() * to_top.GetYUnit();
      style->color = FillComponents(text);
    }
  }
  return context->styles
      .emplace(key, std::make_pair(std::move(hold), std::move(style)))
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
// /DA names in its Tf, through its /DR, then /AcroForm's.
void AppendDefaultAppearanceFont(std::string* out,
                                 CPDF_Document* doc,
                                 const CPDF_Dictionary* annot,
                                 Budget* budget,
                                 bool* cut) {
  RetainPtr<const CPDF_Object> da = EntryFor(annot, "DA");
  if (!da || !da->IsString()) {
    return;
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
  RetainPtr<const CPDF_Object> gloss = EntryFor(annot, "INKB_Gloss");
  if (gloss && gloss->IsStream()) {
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
