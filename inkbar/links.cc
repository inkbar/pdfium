// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Edward Coleridge Smith
//
// See links.h. Reads dictionaries directly, with CPDF_Dest for a destination's
// page and fit, CPDF_NameTree for named destinations and report.h for the
// report's budget and its bounded reads of text.

#include "inkbar/links.h"

#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "core/fpdfapi/parser/cpdf_array.h"
#include "core/fpdfapi/parser/cpdf_boolean.h"
#include "core/fpdfapi/parser/cpdf_dictionary.h"
#include "core/fpdfapi/parser/cpdf_document.h"
#include "core/fpdfapi/parser/cpdf_name.h"
#include "core/fpdfapi/parser/cpdf_number.h"
#include "core/fpdfapi/parser/cpdf_object.h"
#include "core/fpdfapi/parser/cpdf_reference.h"
#include "core/fpdfapi/parser/cpdf_string.h"
#include "core/fpdfdoc/cpdf_dest.h"
#include "core/fpdfdoc/cpdf_nametree.h"
#include "core/fxcrt/bytestring.h"
#include "core/fxcrt/compiler_specific.h"
#include "core/fxcrt/observed_ptr.h"
#include "core/fxcrt/retain_ptr.h"
#include "core/fxcrt/span.h"
#include "core/fxcrt/widestring.h"
#include "fpdfsdk/cpdfsdk_helpers.h"
#include "inkbar/json.h"
#include "inkbar/report.h"

namespace {

constexpr int kMaxOutlineDepth = 64;
constexpr size_t kMaxOutlineItems = 100000;
// The most entries after an explicit destination's fit whose kinds are given.
constexpr size_t kMaxArgKinds = 8;
// The most bytes a JavaScript action's source writes inside its JSON string,
// escapes included, and the most all the sources of one page's links write.
constexpr size_t kMaxScriptBytes = 4096;
constexpr size_t kMaxPageScriptBytes = 1048576;
// Room left for the keys and brackets around a report's lists.
constexpr size_t kClosing = 64;
// What a number of /QuadPoints is charged before it is written.
constexpr size_t kNumberCost = 16;

// Indexed by the PDFDEST_VIEW_* values CPDF_Dest::GetZoomMode() returns.
constexpr std::array<const char*, 9> kFitNames = {
    "Unknown", "XYZ", "Fit", "FitH", "FitV", "FitR", "FitB", "FitBH", "FitBV"};

using inkbar::json::AppendHex;
using inkbar::json::AppendName;
using inkbar::json::AppendNumber;
using inkbar::json::AppendText;
using inkbar::links::PageFinder;
using inkbar::report::Budget;
using inkbar::report::kMaxNumbers;
using inkbar::report::kMaxReportBytes;
using inkbar::report::kMaxTextBytes;
using inkbar::report::ScriptReader;

// What the entries of one report share.
struct Report {
  explicit Report(CPDF_Document* doc) : pages(doc) {}
  Report(const Report&) = delete;
  Report& operator=(const Report&) = delete;

  // The bytes the report may still write.
  Budget budget{kMaxReportBytes - kClosing};
  // Reads the /JS and /Title streams, each once.
  ScriptReader reader{&budget};
  // The bytes of the entry being written that their writer charged.
  size_t charged = 0;
  // The bytes the scripts of this page's links have written so far, or null
  // outside a page.
  size_t* page_scripts = nullptr;
  // Finds the pages destinations name, each once.
  PageFinder pages;
  // A destination's page was not looked up.
  bool pages_cut = false;
};

// |bytes| as hex, charged before they are written. When the budget cannot
// take them it is spent and "" is written: the entry is left out.
void AppendChargedHex(std::string* out,
                      const ByteString& bytes,
                      Report* report) {
  const size_t length = bytes.GetLength();
  if (length > report->budget.left() / 2 ||
      !report->budget.Take(2 * length)) {
    report->budget.Spend();
    out->append("\"\"");
    return;
  }
  report->charged += 2 * length;
  AppendHex(out, bytes);
}

// A name, charged its length before it is written, as AppendChargedHex.
void AppendChargedName(std::string* out,
                       const ByteString& name,
                       Report* report) {
  if (!report->budget.Take(name.GetLength())) {
    out->append("\"\"");
    return;
  }
  report->charged += name.GetLength();
  AppendName(out, name);
}

// A string's bytes as the text PDFium decodes from them, read, cut and
// charged as inkbar::report::AppendDecodedText does it. Returns the bytes
// written inside the JSON string.
size_t AppendCharged(std::string* out,
                     const ByteString& bytes,
                     size_t limit,
                     Report* report,
                     bool* cut) {
  const size_t before = out->size();
  inkbar::report::AppendDecodedText(out, bytes, limit, &report->budget, cut);
  const size_t written = out->size() - before;
  // The quotes are left for the entry to charge.
  report->charged += written - 2;
  return written - 2;
}

// Charges the |written| bytes of an entry, less what their writers charged.
// False when the budget cannot take them or a writer spent it: the entry is
// left out and the list ends there.
bool ChargeEntry(Report* report, size_t written) {
  const size_t charged = std::min(report->charged, written);
  report->charged = 0;
  return !report->budget.spent() && report->budget.Take(written - charged);
}

void AppendKey(std::string* out, const char* key) {
  out->push_back('"');
  out->append(key);
  out->append("\":");
}

const char* Boolean(bool value) {
  return value ? "true" : "false";
}

// A direct object, with a null object taken as absent.
RetainPtr<const CPDF_Object> EntryFor(const CPDF_Dictionary* dict,
                                      const char* key) {
  RetainPtr<const CPDF_Object> object = dict->GetDirectObjectFor(key);
  return object && !object->IsNull() ? object : nullptr;
}

bool IsFiniteNumber(const CPDF_Object* object) {
  const CPDF_Number* number = ToNumber(object);
  return number && std::isfinite(number->GetNumber());
}

// Whether |array| holds only finite numbers.
bool AllFiniteNumbers(const CPDF_Array* array) {
  for (size_t i = 0; i < array->size(); ++i) {
    if (!IsFiniteNumber(array->GetDirectObjectAt(i).Get())) {
      return false;
    }
  }
  return true;
}

// [number, generation] of the object an explicit destination's first entry
// refers to, or null when that entry is not a reference. PDFium keeps no
// generation in a reference, so it is that of the object the file holds under
// the number, 0 when there is none.
void AppendPageRef(std::string* out, const CPDF_Array* dest) {
  RetainPtr<const CPDF_Object> first = dest->GetObjectAt(0);
  const CPDF_Reference* ref = first ? first->AsReference() : nullptr;
  if (!ref) {
    out->append("null");
    return;
  }
  RetainPtr<const CPDF_Object> target = ref->GetDirect();
  out->push_back('[');
  out->append(std::to_string(ref->GetRefObjNum()));
  out->push_back(',');
  out->append(std::to_string(target ? target->GetGenNum() : 0));
  out->push_back(']');
}

// What an explicit destination's array holds, entry by entry, as the file
// wrote it, so a caller can check it as PDF.js does: "argCount", "argKinds"
// for at most the first kMaxArgKinds arguments (each resolved), whether any of
// those is written as a reference ("argIndirect"), "fitKind" and "pageKind".
// Reads at most kMaxArgKinds + 2 entries, however long the array.
void AppendShape(std::string* out, const CPDF_Array* array) {
  const size_t size = array->size();
  out->push_back(',');
  AppendKey(out, "argCount");
  out->append(std::to_string(size > 2 ? size - 2 : 0));
  out->push_back(',');
  AppendKey(out, "argKinds");
  out->push_back('[');
  bool indirect = false;
  for (size_t i = 2; i < size && i < 2 + kMaxArgKinds; ++i) {
    if (i > 2) {
      out->push_back(',');
    }
    RetainPtr<const CPDF_Object> entry = array->GetObjectAt(i);
    indirect = indirect || (entry && entry->IsReference());
    // A reference to no object is the null object.
    RetainPtr<const CPDF_Object> value = entry ? entry->GetDirect() : nullptr;
    out->append(!value || value->IsNull() ? "\"null\""
                : value->IsNumber()        ? "\"number\""
                                           : "\"other\"");
  }
  out->append("],");
  AppendKey(out, "argIndirect");
  out->append(Boolean(indirect));
  out->push_back(',');
  AppendKey(out, "fitKind");
  RetainPtr<const CPDF_Object> fit =
      size >= 2 ? array->GetObjectAt(1) : nullptr;
  out->append(size < 2          ? "\"missing\""
              : !fit             ? "\"other\""
              : fit->IsName()    ? "\"name\""
              : fit->IsString()  ? "\"string\""
                                 : "\"other\"");
  out->push_back(',');
  AppendKey(out, "pageKind");
  const char* page_kind = "\"missing\"";
  if (size > 0) {
    RetainPtr<const CPDF_Object> page = array->GetObjectAt(0);
    page_kind = "\"other\"";
    if (page && page->IsReference()) {
      RetainPtr<const CPDF_Object> target = page->GetDirect();
      if (target && target->IsDictionary()) {
        page_kind = "\"ref\"";
      }
    } else if (const CPDF_Number* number = ToNumber(page.Get())) {
      const float value = number->GetNumber();
      if (number->IsInteger() ||
          (std::isfinite(value) && std::floor(value) == value)) {
        page_kind = "\"integer\"";
      }
    }
  }
  out->append(page_kind);
}

// A local destination names a page of this file. A remote go-to's or a
// launch's /D names a page of another file, and its number is kept as it is.
enum class Where { kLocal, kRemote };

// For a local destination, a page number that is not a page of the document
// is -1, and so is one |pages| did not look up, which sets |*cut|. A named
// destination is charged to |report|; without one it is null.
void AppendDest(std::string* out,
                PageFinder* pages,
                const CPDF_Object* dest,
                Where where,
                Report* report,
                bool* cut) {
  if (dest && (dest->IsString() || dest->IsName())) {
    if (!report) {
      out->append("null");
      return;
    }
    out->push_back('{');
    AppendKey(out, "nameHex");
    AppendChargedHex(out, dest->GetString(), report);
    out->push_back('}');
    return;
  }
  const CPDF_Array* array = dest ? dest->AsArray() : nullptr;
  if (!array) {
    out->append("null");
    return;
  }
  CPDF_Dest explicit_dest(pdfium::WrapRetain(array));
  out->push_back('{');
  AppendKey(out, "page");
  int page = pages->IndexOf(array, cut);
  if (where == Where::kLocal &&
      (page < 0 || page >= pages->doc()->GetPageCount())) {
    page = -1;
  }
  out->append(std::to_string(page));
  out->push_back(',');
  AppendKey(out, "pageRef");
  AppendPageRef(out, array);
  out->push_back(',');
  AppendKey(out, "fit");
  const int mode = explicit_dest.GetZoomMode();
  out->push_back('"');
  out->append(
      kFitNames[mode >= 0 && mode < static_cast<int>(kFitNames.size()) ? mode
                                                                       : 0]);
  out->append("\",");
  AppendKey(out, "args");
  out->push_back('[');
  for (size_t i = 2; i < 6; ++i) {
    if (i > 2) {
      out->push_back(',');
    }
    const CPDF_Number* number = ToNumber(array->GetDirectObjectAt(i).Get());
    if (number) {
      AppendNumber(out, number->GetNumber());
    } else {
      out->append("null");
    }
  }
  out->push_back(']');
  AppendShape(out, array);
  out->push_back('}');
}

// /F of a remote go-to or a launch: a string, or the first string of a file
// specification's platform entries, in the order PDF.js reads them.
void AppendFile(std::string* out,
                const CPDF_Dictionary* action,
                Report* report) {
  RetainPtr<const CPDF_Object> file = EntryFor(action, "F");
  if (file && file->IsString()) {
    AppendChargedHex(out, file->GetString(), report);
    return;
  }
  if (const CPDF_Dictionary* spec = file ? file->AsDictionary() : nullptr) {
    for (const char* key : {"UF", "F", "Unix", "Mac", "DOS"}) {
      RetainPtr<const CPDF_Object> entry = EntryFor(spec, key);
      if (entry && entry->IsString()) {
        AppendChargedHex(out, entry->GetString(), report);
        return;
      }
    }
  }
  out->append("null");
}

void AppendAction(std::string* out,
                  const CPDF_Dictionary* action,
                  Report* report) {
  if (!action) {
    out->append("null");
    return;
  }
  const ByteString s = action->GetNameFor("S");
  out->push_back('{');
  AppendKey(out, "s");
  AppendChargedName(out, s, report);
  if (s == "URI") {
    out->push_back(',');
    AppendKey(out, "uriHex");
    RetainPtr<const CPDF_Object> uri = EntryFor(action, "URI");
    const bool readable = uri && (uri->IsString() || uri->IsName());
    AppendChargedHex(out, readable ? uri->GetString() : ByteString(), report);
    out->push_back(',');
    AppendKey(out, "uriKind");
    out->append(!readable          ? "null"
                : uri->IsString() ? "\"string\""
                                  : "\"name\"");
  } else if (s == "GoTo") {
    out->push_back(',');
    AppendKey(out, "dest");
    AppendDest(out, &report->pages, EntryFor(action, "D").Get(), Where::kLocal,
               report, &report->pages_cut);
  } else if (s == "GoToR" || s == "Launch") {
    out->push_back(',');
    AppendKey(out, "fileHex");
    AppendFile(out, action, report);
    out->push_back(',');
    AppendKey(out, "fileKind");
    RetainPtr<const CPDF_Object> file = EntryFor(action, "F");
    out->append(!file                 ? "null"
                : file->IsString()     ? "\"string\""
                : file->IsDictionary() ? "\"spec\""
                                       : "null");
    out->push_back(',');
    AppendKey(out, "dest");
    AppendDest(out, &report->pages, EntryFor(action, "D").Get(),
               Where::kRemote, report, &report->pages_cut);
    out->push_back(',');
    AppendKey(out, "newWindow");
    const CPDF_Boolean* new_window =
        ToBoolean(EntryFor(action, "NewWindow").Get());
    out->append(new_window ? Boolean(new_window->GetInteger() != 0) : "null");
  } else if (s == "Named") {
    out->push_back(',');
    AppendKey(out, "name");
    RetainPtr<const CPDF_Object> name = EntryFor(action, "N");
    AppendChargedName(
        out, name && name->IsName() ? name->GetString() : ByteString(), report);
  } else if (s == "JavaScript") {
    out->push_back(',');
    AppendKey(out, "js");
    // As CPDF_Action::GetJavaScript() finds it.
    RetainPtr<const CPDF_Object> js = action->GetDirectObjectFor("JS");
    size_t outside_page = 0;
    size_t* written =
        report->page_scripts ? report->page_scripts : &outside_page;
    const size_t limit = report->page_scripts
                             ? std::min(kMaxScriptBytes,
                                        kMaxPageScriptBytes - *written)
                             : kMaxScriptBytes;
    bool cut = false;
    if (js && js->IsString()) {
      // Only the start of a string is read, however long it is.
      *written += AppendCharged(out, js->GetString(), limit, report, &cut);
    } else if (js && js->IsStream() && report->reader.Work(1)) {
      bool read_cut = false;
      const WideString& text = report->reader.Text(js.Get(), &read_cut);
      AppendText(out, inkbar::json::CutText(text, limit, written, &cut));
      cut = cut || read_cut;
    } else {
      cut = js && js->IsStream();
      out->append("\"\"");
    }
    if (cut) {
      out->push_back(',');
      AppendKey(out, "scriptTruncated");
      out->append("true");
    }
  }
  out->push_back('}');
}

void AppendAnnotEntry(std::string* out,
                      size_t index,
                      const CPDF_Dictionary* annot,
                      bool rect_ok,
                      bool has_quads,
                      bool quads_ok,
                      Report* report) {
  out->push_back('{');
  AppendKey(out, "index");
  out->append(std::to_string(index));
  out->push_back(',');
  AppendKey(out, "subtype");
  AppendChargedName(out, annot->GetNameFor("Subtype"), report);
  out->push_back(',');
  AppendKey(out, "flags");
  out->append(std::to_string(annot->GetIntegerFor("F")));
  out->push_back(',');
  AppendKey(out, "obj");
  out->append(std::to_string(annot->GetObjNum()));
  out->push_back(',');
  AppendKey(out, "generation");
  out->append(std::to_string(annot->GetGenNum()));
  out->push_back(',');
  AppendKey(out, "rectOk");
  out->append(Boolean(rect_ok));
  out->push_back(',');
  AppendKey(out, "hasQuads");
  out->append(Boolean(has_quads));
  out->push_back(',');
  AppendKey(out, "quadsOk");
  out->append(Boolean(quads_ok));
  out->push_back('}');
}

void AppendLink(std::string* out,
                size_t index,
                const CPDF_Dictionary* annot,
                const CPDF_Array* rect,
                const CPDF_Array* quads,
                Report* report) {
  out->push_back('{');
  AppendKey(out, "index");
  out->append(std::to_string(index));
  out->push_back(',');
  AppendKey(out, "rect");
  CFX_FloatRect box;
  if (rect) {
    box = CFX_FloatRect(rect->GetFloatAt(0), rect->GetFloatAt(1),
                        rect->GetFloatAt(2), rect->GetFloatAt(3));
    box.Normalize();
  }
  out->push_back('[');
  AppendNumber(out, box.left);
  out->push_back(',');
  AppendNumber(out, box.bottom);
  out->push_back(',');
  AppendNumber(out, box.right);
  out->push_back(',');
  AppendNumber(out, box.top);
  out->append("],");
  AppendKey(out, "quads");
  // The numbers are charged 16 each before any is written.
  if (quads && (quads->size() > kMaxNumbers ||
                !report->budget.Take(kNumberCost * quads->size()))) {
    report->budget.Spend();
    out->append("null");
  } else if (quads) {
    report->charged += kNumberCost * quads->size();
    out->push_back('[');
    for (size_t i = 0; i < quads->size(); ++i) {
      if (i > 0) {
        out->push_back(',');
      }
      AppendNumber(out, quads->GetFloatAt(i));
    }
    out->push_back(']');
  } else {
    out->append("null");
  }
  out->push_back(',');
  AppendKey(out, "dest");
  RetainPtr<const CPDF_Object> dest = EntryFor(annot, "Dest");
  AppendDest(out, &report->pages, dest.Get(), Where::kLocal, report,
             &report->pages_cut);
  // /Dest is there, null included, but is no destination: not a string, a
  // name or an array.
  if (annot->KeyExist("Dest") &&
      !(dest && (dest->IsString() || dest->IsName() || dest->IsArray()))) {
    out->push_back(',');
    AppendKey(out, "destInvalid");
    out->append("true");
  }
  out->push_back(',');
  AppendKey(out, "action");
  RetainPtr<const CPDF_Object> a = EntryFor(annot, "A");
  AppendAction(out, a ? a->AsDictionary() : nullptr, report);
  out->push_back(',');
  AppendKey(out, "aa");
  RetainPtr<const CPDF_Object> aa_object = EntryFor(annot, "AA");
  const CPDF_Dictionary* aa = aa_object ? aa_object->AsDictionary() : nullptr;
  RetainPtr<const CPDF_Dictionary> trigger = aa ? aa->GetDictFor("D") : nullptr;
  if (!trigger && aa) {
    trigger = aa->GetDictFor("U");
  }
  AppendAction(out, trigger.Get(), report);
  out->push_back('}');
}

struct OutlineWalk {
  Report* report;
  std::string* out;
  std::set<const CPDF_Dictionary*> seen;
  size_t items = 0;
  bool truncated = false;
  bool stopped = false;
};

// False when the report's budget could not take the item: it is left out.
bool AppendOutlineItem(OutlineWalk* walk,
                       const CPDF_Dictionary* item,
                       int depth) {
  std::string* out = walk->out;
  Report* report = walk->report;
  const size_t mark = out->size();
  if (walk->items > 0) {
    out->push_back(',');
  }
  out->push_back('{');
  AppendKey(out, "depth");
  out->append(std::to_string(depth));
  out->push_back(',');
  AppendKey(out, "title");
  // As CPDF_Dictionary::GetUnicodeTextFor() reads it: a string's or a name's
  // bytes, or a stream's data, as text.
  RetainPtr<const CPDF_Object> title = item->GetDirectObjectFor("Title");
  bool cut = false;
  if (title && (title->IsString() || title->IsName())) {
    AppendCharged(out, title->GetString(), kMaxTextBytes, report, &cut);
  } else if (title && title->IsStream() && report->reader.Work(1)) {
    bool read_cut = false;
    const WideString& text = report->reader.Text(title.Get(), &read_cut);
    size_t written = 0;
    AppendText(out,
               inkbar::json::CutText(text, kMaxTextBytes, &written, &cut));
    cut = cut || read_cut;
  } else {
    cut = title && title->IsStream();
    out->append("\"\"");
  }
  walk->truncated = walk->truncated || cut;
  out->push_back(',');
  AppendKey(out, "flags");
  out->append(std::to_string(item->GetIntegerFor("F")));
  out->push_back(',');
  AppendKey(out, "count");
  out->append(std::to_string(item->GetIntegerFor("Count")));
  out->push_back(',');
  AppendKey(out, "dest");
  AppendDest(out, &report->pages, EntryFor(item, "Dest").Get(), Where::kLocal,
             report, &report->pages_cut);
  out->push_back(',');
  AppendKey(out, "action");
  RetainPtr<const CPDF_Object> a = EntryFor(item, "A");
  AppendAction(out, a ? a->AsDictionary() : nullptr, report);
  out->push_back('}');
  if (!ChargeEntry(report, out->size() - mark)) {
    out->resize(mark);
    return false;
  }
  ++walk->items;
  return true;
}

// Appends the children of |parent|, which sit at |depth|, and theirs.
void WalkOutline(OutlineWalk* walk, const CPDF_Dictionary* parent, int depth) {
  for (RetainPtr<const CPDF_Dictionary> item = parent->GetDictFor("First");
       item; item = item->GetDictFor("Next")) {
    if (walk->stopped) {
      return;
    }
    if (depth >= kMaxOutlineDepth || walk->items >= kMaxOutlineItems ||
        !walk->seen.insert(item.Get()).second) {
      walk->truncated = true;
      walk->stopped = walk->items >= kMaxOutlineItems;
      return;
    }
    if (!AppendOutlineItem(walk, item.Get(), depth)) {
      walk->truncated = true;
      walk->stopped = true;
      return;
    }
    WalkOutline(walk, item.Get(), depth + 1);
  }
}

// The index of each object in a document's page tree, as PageFinder in
// links.h describes it. Forgotten when the document is destroyed.
class PageTable final : public Observable::ObserverIface {
 public:
  explicit PageTable(CPDF_Document* doc) : doc_(doc) {
    doc_->AddObserver(this);
    Walk();
  }
  ~PageTable() override = default;

  // Erases this table, which deletes it.
  void OnObservableDestroyed() override;

  int IndexOf(uint32_t number, bool* cut) const {
    const auto found = std::lower_bound(
        found_.begin(), found_.end(), number,
        [](const Found& entry, uint32_t value) { return entry.number < value; });
    if (found == found_.end() || found->number != number) {
      if (!whole_) {
        *cut = true;
      }
      return -1;
    }
    // A corrupt page tree may give an index that is no page.
    return found->index < static_cast<uint32_t>(doc_->GetPageCount())
               ? static_cast<int>(found->index)
               : -1;
  }

 private:
  struct Found {
    uint32_t number;
    uint32_t index;
  };
  struct Level {
    RetainPtr<const CPDF_Dictionary> node;
    RetainPtr<const CPDF_Array> kids;
    size_t next = 0;
  };
  // FindPageIndex() in cpdf_document.cpp stops at this depth.
  static constexpr size_t kMaxLevel = 1024;

  bool Charge(uint64_t cost) {
    if (cost > left_) {
      left_ = 0;
      whole_ = false;
      return false;
    }
    left_ -= cost;
    return true;
  }

  void Add(uint32_t number, uint64_t index) {
    // The walk reads at most kMaxPageWalk entries, so an index fits. One
    // that is no page still stands, as the first found for its object.
    if (number) {
      found_.push_back({number, static_cast<uint32_t>(index)});
    }
  }

  // Reads |node|, |level| levels down, as FindPageIndex() does before it
  // walks the node's kids, and puts it on |levels| when they are to be
  // walked. False when the allowance is spent.
  bool Enter(RetainPtr<const CPDF_Dictionary> node,
             size_t level,
             std::vector<Level>* levels) {
    if (!Charge(1)) {
      return false;
    }
    if (!node->KeyExist("Kids")) {
      Add(node->GetObjNum(), index_);
      ++index_;
      return true;
    }
    RetainPtr<const CPDF_Array> kids = node->GetArrayFor("Kids");
    if (!kids || level >= kMaxLevel) {
      return true;
    }
    // A count that is not positive: 0 is passed over, and a negative one is
    // a size larger than any /Kids.
    const int count = node->GetIntegerFor("Count");
    if (count == 0) {
      return true;
    }
    if (count > 0 && static_cast<size_t>(count) == kids->size()) {
      if (!Charge(kids->size())) {
        return false;
      }
      for (size_t i = 0; i < kids->size(); ++i) {
        RetainPtr<const CPDF_Reference> kid = ToReference(kids->GetObjectAt(i));
        if (kid) {
          Add(kid->GetRefObjNum(), index_ + i);
        }
      }
    }
    levels->push_back({std::move(node), std::move(kids), 0});
    return true;
  }

  void Walk() {
    const CPDF_Dictionary* root = doc_->GetRoot();
    RetainPtr<const CPDF_Dictionary> pages =
        root ? root->GetDictFor("Pages") : nullptr;
    std::vector<Level> levels;
    bool going = pages && Enter(std::move(pages), 0, &levels);
    while (going && !levels.empty()) {
      Level& top = levels.back();
      if (top.next >= top.kids->size()) {
        levels.pop_back();
        continue;
      }
      if (!Charge(1)) {
        break;
      }
      RetainPtr<const CPDF_Dictionary> kid = top.kids->GetDictAt(top.next++);
      if (!kid || kid == top.node) {
        continue;
      }
      // |top| may move when a level is added; it is not used again.
      going = Enter(std::move(kid), levels.size(), &levels);
    }
    // The first found for each object, in order of object number.
    std::stable_sort(found_.begin(), found_.end(),
                     [](const Found& a, const Found& b) {
                       return a.number < b.number;
                     });
    found_.erase(std::unique(found_.begin(), found_.end(),
                             [](const Found& a, const Found& b) {
                               return a.number == b.number;
                             }),
                 found_.end());
    found_.shrink_to_fit();
  }

  CPDF_Document* const doc_;
  std::vector<Found> found_;
  uint64_t index_ = 0;
  uint64_t left_ = inkbar::links::kMaxPageWalk;
  bool whole_ = true;
};

std::map<CPDF_Document*, std::unique_ptr<PageTable>>& PageTables() {
  static auto* tables = new std::map<CPDF_Document*, std::unique_ptr<PageTable>>;
  return *tables;
}

void PageTable::OnObservableDestroyed() {
  PageTables().erase(doc_);
}

const PageTable* PagesFor(CPDF_Document* doc) {
  auto& tables = PageTables();
  auto it = tables.find(doc);
  if (it == tables.end()) {
    it = tables.emplace(doc, std::make_unique<PageTable>(doc)).first;
  }
  return it->second.get();
}

char* Copy(const std::string& text) {
  char* json = static_cast<char*>(malloc(text.size() + 1));
  if (json) {
    memcpy(json, text.c_str(), text.size() + 1);
  }
  return json;
}

}  // namespace

namespace inkbar::links {

int PageFinder::IndexOf(const CPDF_Array* dest, bool* cut) {
  // As CPDF_Dest::GetDestPageIndex() reads the first entry.
  RetainPtr<const CPDF_Object> page = dest->GetDirectObjectAt(0);
  if (!page) {
    return -1;
  }
  if (page->IsNumber()) {
    return page->GetInteger();
  }
  if (!page->IsDictionary()) {
    return -1;
  }
  const uint32_t number = page->GetObjNum();
  if (!number) {
    return -1;
  }
  return PagesFor(doc_)->IndexOf(number, cut);
}

void AppendLocalDest(std::string* out,
                     PageFinder* pages,
                     const CPDF_Object* dest,
                     bool* cut) {
  AppendDest(out, pages, dest, Where::kLocal, nullptr, cut);
}

}  // namespace inkbar::links

extern "C" {

char* INK_Links_Page(FPDF_DOCUMENT doc, int page_index) {
  ScopedFPDFDocumentView view(doc);
  CPDF_Document* pdf = view.Get();
  if (!pdf || page_index < 0 || page_index >= pdf->GetPageCount()) {
    return nullptr;
  }
  RetainPtr<const CPDF_Dictionary> page = pdf->GetPageDictionary(page_index);
  if (!page) {
    return nullptr;
  }
  std::string annots_json = "{\"annots\":[";
  std::string links_json = "\"links\":[";
  bool first_annot = true;
  bool first_link = true;
  bool truncated = false;
  size_t page_scripts = 0;
  Report report(pdf);
  report.page_scripts = &page_scripts;
  RetainPtr<const CPDF_Array> annots = page->GetArrayFor("Annots");
  for (size_t i = 0; annots && i < annots->size(); ++i) {
    // Only a dictionary is an annotation. GetDictAt() would also give a
    // stream's dictionary.
    RetainPtr<const CPDF_Object> entry = annots->GetDirectObjectAt(i);
    RetainPtr<const CPDF_Dictionary> annot =
        entry ? pdfium::WrapRetain(entry->AsDictionary()) : nullptr;
    if (!annot) {
      continue;
    }
    RetainPtr<const CPDF_Object> rect_object = EntryFor(annot.Get(), "Rect");
    const CPDF_Array* rect = rect_object ? rect_object->AsArray() : nullptr;
    const bool rect_ok = rect && rect->size() == 4 && AllFiniteNumbers(rect);
    RetainPtr<const CPDF_Object> quads_object =
        EntryFor(annot.Get(), "QuadPoints");
    const CPDF_Array* quads = quads_object ? quads_object->AsArray() : nullptr;
    // Reading an array's numbers is charged one a number, so an array many
    // annotations share is not read without end.
    if (quads && !report.budget.Take(quads->size())) {
      truncated = true;
      break;
    }
    const bool quads_well_formed = quads && !quads->IsEmpty() &&
                                   quads->size() % 8 == 0 &&
                                   AllFiniteNumbers(quads);
    const bool quads_ok = !quads_object || quads_well_formed;

    const size_t annots_mark = annots_json.size();
    const size_t links_mark = links_json.size();
    if (!first_annot) {
      annots_json.push_back(',');
    }
    AppendAnnotEntry(&annots_json, i, annot.Get(), rect_ok, !!quads_object,
                     quads_ok, &report);
    const bool link = annot->GetNameFor("Subtype") == "Link";
    if (link) {
      if (!first_link) {
        links_json.push_back(',');
      }
      AppendLink(&links_json, i, annot.Get(), rect_ok ? rect : nullptr,
                 quads_well_formed ? quads : nullptr, &report);
    }
    // An annotation the budget cannot take is left out of both lists, and
    // they end there.
    if (!ChargeEntry(&report, annots_json.size() - annots_mark +
                                  links_json.size() - links_mark)) {
      annots_json.resize(annots_mark);
      links_json.resize(links_mark);
      truncated = true;
      break;
    }
    first_annot = false;
    first_link = first_link && !link;
  }
  annots_json.append("],");
  links_json.push_back(']');
  if (truncated || report.pages_cut) {
    links_json.append(",\"truncated\":true");
  }
  links_json.push_back('}');
  return Copy(annots_json + links_json);
}

char* INK_Outline(FPDF_DOCUMENT doc) {
  ScopedFPDFDocumentView view(doc);
  CPDF_Document* pdf = view.Get();
  if (!pdf) {
    return nullptr;
  }
  std::string out = "{\"items\":[";
  Report report(pdf);
  OutlineWalk walk{&report, &out};
  const CPDF_Dictionary* root = pdf->GetRoot();
  RetainPtr<const CPDF_Dictionary> outlines =
      root ? root->GetDictFor("Outlines") : nullptr;
  if (outlines) {
    walk.seen.insert(outlines.Get());
    WalkOutline(&walk, outlines.Get(), 0);
  }
  out.append("],\"truncated\":");
  out.append(Boolean(walk.truncated || report.pages_cut));
  out.push_back('}');
  return Copy(out);
}

char* INK_Dest_Named(FPDF_DOCUMENT doc, const unsigned char* name, int len) {
  ScopedFPDFDocumentView view(doc);
  CPDF_Document* pdf = view.Get();
  if (!pdf) {
    return nullptr;
  }
  if (!pdf->GetRoot() || !name || len <= 0) {
    return Copy("null");
  }
  const ByteString key(ByteStringView(UNSAFE_BUFFERS(
      pdfium::span<const uint8_t>(name, static_cast<size_t>(len)))));
  RetainPtr<const CPDF_Array> dest = CPDF_NameTree::LookupNamedDest(pdf, key);
  std::string out;
  PageFinder pages(pdf);
  bool cut = false;
  AppendDest(&out, &pages, dest.Get(), Where::kLocal, nullptr, &cut);
  return Copy(out);
}

void INK_Json_Free(char* json) {
  free(json);
}

}  // extern "C"
