// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Edward Coleridge Smith
//
// See form.h. The form is read through the same reconciled form
// EPDFForm_LoadModel builds (epdf::BuildReconciledForm's phases), so the
// fields, their widgets and their origin are the model's; the rest is read
// from the dictionaries. Nothing is written.

#include "inkbar/form.h"

#include <algorithm>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "core/fpdfapi/parser/cpdf_array.h"
#include "core/fpdfapi/parser/cpdf_dictionary.h"
#include "core/fpdfapi/parser/cpdf_document.h"
#include "core/fpdfapi/parser/cpdf_number.h"
#include "core/fpdfapi/parser/cpdf_object.h"
#include "core/fpdfapi/parser/cpdf_parser.h"
#include "core/fpdfapi/parser/cpdf_reference.h"
#include "core/fpdfapi/parser/cpdf_security_handler.h"
#include "core/fpdfapi/parser/cpdf_string.h"
#include "core/fpdfdoc/cpdf_defaultappearance.h"
#include "core/fpdfdoc/cpdf_formcontrol.h"
#include "core/fpdfdoc/cpdf_formfield.h"
#include "core/fpdfdoc/cpdf_interactiveform.h"
#include "core/fxcrt/retain_ptr.h"
#include "core/fxcrt/widestring.h"
#include "fpdfsdk/cpdfsdk_helpers.h"
#include "fpdfsdk/epdf_form_helpers.h"
#include "inkbar/json.h"
#include "inkbar/links.h"
#include "inkbar/report.h"

namespace {

using inkbar::json::AppendHex;
using inkbar::json::AppendText;
using inkbar::links::PageFinder;
using inkbar::report::AppendDecodedText;
using inkbar::report::AppendFileName;
using inkbar::report::AppendFileText;
using inkbar::report::AppendKey;
using inkbar::report::AppendNextKey;
using inkbar::report::AppendNumber;
using inkbar::report::AppendNumbers;
using inkbar::report::AppendRef;
using inkbar::report::ScriptReader;
using inkbar::report::AppendWideText;
using inkbar::report::Boolean;
using inkbar::report::Budget;
using inkbar::report::EntryFor;
using inkbar::report::kEntryCost;
using inkbar::report::kItemCost;
using inkbar::report::kMaxDecodeBytes;
using inkbar::report::kMaxDepth;
using inkbar::report::kMaxNumbers;
using inkbar::report::kMaxReportBytes;
using inkbar::report::kMaxTextBytes;

constexpr size_t kMaxFields = 50000;
// The most levels of /Parent CPDF_InteractiveForm::ReconcileWidget() climbs
// from a widget the page sweep found.
constexpr int kMaxSweepClimb = 32;
// The most names, and the most nodes, read from the /Names /JavaScript tree.
constexpr size_t kMaxNames = 50000;
// Room left for the keys that close a report.
constexpr size_t kClosing = 256;

// Where a dictionary sits: page index and place in that page's /Annots.
using Places = std::map<const CPDF_Dictionary*, std::pair<int, int>>;

// What a walk of /Fields and its /Kids found.
struct FieldTree {
  // Every dictionary reached, each once.
  std::set<const CPDF_Dictionary*> seen;
  // The deepest level reached; 1 for a top-level field.
  int deepest = 0;
  // A dictionary or a /Kids array was reached a second time.
  bool revisits = false;
  // More than kMaxFields dictionaries: the walk stopped there.
  bool too_many = false;
  // A /Kids array lay deeper than kMaxDepth: the walk did not go there.
  bool too_deep = false;
};

// Walks /Fields and its /Kids, each dictionary and each array once, so a
// /Kids array that many fields share is read once.
FieldTree WalkFieldTree(const CPDF_Array* fields) {
  FieldTree tree;
  std::set<const CPDF_Array*> arrays;
  std::vector<std::pair<RetainPtr<const CPDF_Array>, int>> stack;
  if (fields) {
    arrays.insert(fields);
    stack.emplace_back(pdfium::WrapRetain(fields), 1);
  }
  while (!stack.empty()) {
    RetainPtr<const CPDF_Array> array = std::move(stack.back().first);
    const int depth = stack.back().second;
    stack.pop_back();
    for (size_t i = 0; i < array->size(); ++i) {
      RetainPtr<const CPDF_Dictionary> field = array->GetDictAt(i);
      if (!field) {
        continue;
      }
      if (!tree.seen.insert(field.Get()).second) {
        tree.revisits = true;
        continue;
      }
      if (tree.seen.size() > kMaxFields) {
        tree.too_many = true;
        return tree;
      }
      tree.deepest = std::max(tree.deepest, depth);
      RetainPtr<const CPDF_Array> kids = field->GetArrayFor("Kids");
      if (!kids) {
        continue;
      }
      if (!arrays.insert(kids.Get()).second) {
        tree.revisits = true;
        continue;
      }
      if (depth >= kMaxDepth) {
        tree.too_deep = true;
        continue;
      }
      stack.emplace_back(std::move(kids), depth + 1);
    }
  }
  return tree;
}

// Where each dictionary sits in FieldWalk's order.
using WalkIndex = std::map<const CPDF_Dictionary*, int>;

// A depth first walk of /Fields and /Kids, each array in the file's order,
// every dictionary reached once (the first time) and each /Kids array read
// once, at most kMaxDepth levels and kMaxFields dictionaries.
struct FieldWalk {
  std::vector<RetainPtr<const CPDF_Dictionary>> order;
  // For each of |order|, the dictionary whose /Kids the walk reached it
  // through, null for an entry of /Fields.
  std::vector<const CPDF_Dictionary*> parent;
  WalkIndex index;
  // A cap cut the walk short.
  bool cut = false;
};

FieldWalk WalkFields(const CPDF_Array* fields) {
  FieldWalk walk;
  std::set<const CPDF_Array*> arrays;
  // Entries to visit, last first, with their depth and the dictionary whose
  // /Kids holds them.
  struct Entry {
    RetainPtr<const CPDF_Object> object;
    int depth;
    const CPDF_Dictionary* parent;
  };
  std::vector<Entry> stack;
  const auto push = [&](const CPDF_Array* array, int depth,
                        const CPDF_Dictionary* parent) {
    for (size_t i = array->size(); i > 0; --i) {
      RetainPtr<const CPDF_Object> entry = array->GetObjectAt(i - 1);
      if (entry) {
        stack.push_back({std::move(entry), depth, parent});
      }
    }
  };
  if (fields) {
    arrays.insert(fields);
    push(fields, 1, nullptr);
  }
  while (!stack.empty()) {
    RetainPtr<const CPDF_Object> object = stack.back().object->GetDirect();
    const int depth = stack.back().depth;
    const CPDF_Dictionary* parent = stack.back().parent;
    stack.pop_back();
    RetainPtr<const CPDF_Dictionary> dict = ToDictionary(std::move(object));
    if (!dict || walk.index.count(dict.Get())) {
      continue;
    }
    if (walk.order.size() == kMaxFields) {
      walk.cut = true;
      break;
    }
    walk.index.emplace(dict.Get(), static_cast<int>(walk.order.size()));
    walk.order.push_back(dict);
    walk.parent.push_back(parent);
    RetainPtr<const CPDF_Object> kids_object = EntryFor(dict.Get(), "Kids");
    const CPDF_Array* kids = kids_object ? kids_object->AsArray() : nullptr;
    if (!kids || !arrays.insert(kids).second) {
      continue;
    }
    if (depth >= kMaxDepth) {
      walk.cut = true;
      continue;
    }
    push(kids, depth + 1, dict.Get());
  }
  return walk;
}

// The most bytes of /T one full name may hold, and the most all the names
// costed may hold between them. PDFium keeps a name as text of 4 bytes a
// character, in its field tree and again while it reads one, and the report
// keeps the names it wrote to find /CO's entries by. Loading and reporting a
// form grew the heap by about 7 bytes for each byte of name measured: 114 MB
// for 256 names of 64 KB, 126 MB for 16,000 of 1 KB, and 216 MB to 244 MB
// for 32 MB of names, so 16 MB is the most that stays under 200 MB. It is
// also what a report writes: a form with more could not give all its names.
// Names in real files are under 1 KB; 64 KB leaves room for any a person
// wrote and keeps one name's copies under 1 MB.
constexpr uint64_t kMaxNameBytes = 64 * 1024;
constexpr uint64_t kMaxNamesBytes = 16 * 1024 * 1024;

// What reading full names costs, and allowances of it.
// CPDF_FormField::GetFullNameForDict() climbs /Parent and puts each /T in
// front of the name so far, so the bytes of a /T are copied once for every
// level from its dictionary down to the one named: a name costs that many
// bytes of work and kLevelCost a level, of which kMaxDecodeBytes may be
// spent, and its own bytes of the kMaxNamesBytes that may be held. A name
// over kMaxNameBytes is refused. A dictionary's cost is worked out once, so
// costing every dictionary of a file takes time in line with their number.
class NameCost {
 public:
  // Takes the cost of |dict|'s full name. False, with the allowances spent,
  // when the name is too long or less is left.
  bool Take(const CPDF_Dictionary* dict) {
    const Cost cost = Of(dict);
    if (cost.name > kMaxNameBytes || cost.work > work_left_ ||
        cost.name > held_left_) {
      work_left_ = 0;
      held_left_ = 0;
      return false;
    }
    work_left_ -= cost.work;
    held_left_ -= cost.name;
    return true;
  }
  void Refill() {
    work_left_ = kMaxDecodeBytes;
    held_left_ = kMaxNamesBytes;
  }

 private:
  static constexpr uint64_t kLevelCost = 16;
  // More than any allowance: a cost is kept no larger.
  static constexpr uint64_t kMost = kMaxDecodeBytes + 1;
  struct Cost {
    uint64_t work = 0;
    uint64_t levels = 0;
    // The bytes of /T the name holds.
    uint64_t name = 0;
  };

  // The bytes of the /T CPDF_FormField reads as a name part: a string or a
  // name, and only a string through a reference.
  static uint64_t PartBytes(const CPDF_Dictionary* dict) {
    RetainPtr<const CPDF_Object> part = dict->GetObjectFor("T");
    if (part && part->IsReference()) {
      part = part->GetDirect();
      return part && part->IsString() ? part->GetString().GetLength() : 0;
    }
    return part && (part->IsString() || part->IsName())
               ? part->GetString().GetLength()
               : 0;
  }

  Cost Of(const CPDF_Dictionary* dict) {
    // Up /Parent to the top, to a dictionary costed before or to one already
    // on the way, where PDFium stops too.
    std::vector<const CPDF_Dictionary*> path;
    std::set<const CPDF_Dictionary*> on_path;
    Cost cost;
    bool loop = false;
    const CPDF_Dictionary* level = dict;
    while (level) {
      const auto known = known_.find(level);
      if (known != known_.end()) {
        cost = known->second;
        break;
      }
      if (!on_path.insert(level).second) {
        loop = true;
        break;
      }
      path.push_back(level);
      level = level->GetDictFor("Parent").Get();
    }
    for (size_t i = path.size(); i > 0; --i) {
      const uint64_t part = PartBytes(path[i - 1]);
      cost.levels = std::min(cost.levels + 1, kMost);
      cost.work = std::min(cost.work + part * cost.levels + kLevelCost, kMost);
      cost.name = std::min(cost.name + part, kMost);
      known_[path[i - 1]] = cost;
    }
    if (loop) {
      // A name read from inside a loop of /Parent takes in all of it: each
      // dictionary on the way costs what the first does.
      for (const CPDF_Dictionary* each : path) {
        known_[each] = cost;
      }
    }
    return cost;
  }

  std::map<const CPDF_Dictionary*, Cost> known_;
  uint64_t work_left_ = kMaxDecodeBytes;
  uint64_t held_left_ = kMaxNamesBytes;
};

// Every dictionary in every page's /Annots, resolved as
// epdf::SweepPageWidgets resolves them, so a control's widget dictionary is
// found by the dictionary itself; its first place wins. Counts in
// |*reconciled| the dictionaries the sweep would add to the form, each once:
// the widgets the field tree does not hold that have /FT along /Parent, and
// with each, as CPDF_InteractiveForm::ReconcileWidget() loads them, every
// dictionary under the top of its /Parent chain (32 levels up at most) that
// the field tree does not hold. Each /Kids array is read once, and none once
// the count has passed kMaxFields. Takes the cost of each one's full name
// from |names|, and clears |*names_fit| when it has too little left.
Places SweepPlaces(CPDF_Document* doc,
                   const std::set<const CPDF_Dictionary*>& tree,
                   size_t* reconciled,
                   NameCost* names,
                   bool* names_fit) {
  Places places;
  // The dictionaries counted and the /Kids arrays read.
  std::set<const CPDF_Dictionary*> swept;
  std::set<const CPDF_Array*> arrays;
  const auto count = [&](const CPDF_Dictionary* dict) {
    if (tree.count(dict) || !swept.insert(dict).second) {
      return false;
    }
    ++*reconciled;
    *names_fit = *names_fit && names->Take(dict);
    return true;
  };
  const auto full = [&] { return tree.size() + *reconciled > kMaxFields; };
  const int page_count = doc->GetPageCount();
  for (int i = 0; i < page_count; ++i) {
    RetainPtr<const CPDF_Dictionary> page = doc->GetPageDictionary(i);
    RetainPtr<const CPDF_Array> annots =
        page ? page->GetArrayFor("Annots") : nullptr;
    for (size_t j = 0; annots && j < annots->size(); ++j) {
      RetainPtr<const CPDF_Object> element = annots->GetObjectAt(j);
      RetainPtr<const CPDF_Dictionary> annot;
      if (const CPDF_Reference* ref =
              element ? element->AsReference() : nullptr) {
        annot =
            ToDictionary(doc->GetOrParseIndirectObject(ref->GetRefObjNum()));
      } else {
        annot = ToDictionary(std::move(element));
      }
      if (!annot ||
          !places.try_emplace(annot.Get(), i, static_cast<int>(j)).second) {
        continue;
      }
      if (annot->GetNameFor("Subtype") == "Widget" &&
          !tree.count(annot.Get()) &&
          !swept.count(annot.Get()) &&
          CPDF_FormField::GetFieldAttrForDict(annot.Get(), "FT")) {
        // The top of the /Parent chain, as ReconcileWidget() climbs it.
        const CPDF_Dictionary* top = annot.Get();
        std::vector<const CPDF_Dictionary*> climbed = {top};
        for (int level = 0; level < kMaxSweepClimb; ++level) {
          RetainPtr<const CPDF_Dictionary> parent = top->GetDictFor("Parent");
          if (!parent || std::find(climbed.begin(), climbed.end(),
                                   parent.Get()) != climbed.end()) {
            break;
          }
          climbed.push_back(parent.Get());
          top = parent.Get();
        }
        // What the field tree holds it has read, and all below it.
        std::vector<const CPDF_Dictionary*> stack;
        if (!full() && count(top)) {
          stack.push_back(top);
        }
        while (!stack.empty() && !full()) {
          const CPDF_Dictionary* dict = stack.back();
          stack.pop_back();
          RetainPtr<const CPDF_Array> kids = dict->GetArrayFor("Kids");
          if (!kids || !arrays.insert(kids.Get()).second) {
            continue;
          }
          for (size_t k = 0; k < kids->size() && !full(); ++k) {
            RetainPtr<const CPDF_Dictionary> kid = kids->GetDictAt(k);
            if (kid && count(kid.Get())) {
              stack.push_back(kid.Get());
            }
          }
        }
        // A widget its parent does not list is loaded by itself.
        count(annot.Get());
      }
    }
  }
  return places;
}

const char* KindOf(CPDF_FormField::Type type) {
  switch (type) {
    case CPDF_FormField::kPushButton:
      return "button";
    case CPDF_FormField::kRadioButton:
      return "radio";
    case CPDF_FormField::kCheckBox:
      return "checkbox";
    case CPDF_FormField::kText:
    case CPDF_FormField::kRichText:
    case CPDF_FormField::kFile:
      return "text";
    case CPDF_FormField::kListBox:
      return "list";
    case CPDF_FormField::kComboBox:
      return "combo";
    case CPDF_FormField::kSign:
      return "signature";
    case CPDF_FormField::kUnknown:
      return "unknown";
  }
  return "unknown";
}

void AppendObjectNumber(std::string* out, const CPDF_Object* object) {
  if (object->GetObjNum() != 0) {
    AppendNextKey(out, "objectNumber");
    out->append(std::to_string(object->GetObjNum()));
    AppendNextKey(out, "generation");
    out->append(std::to_string(object->GetGenNum()));
  }
}

void AppendTextFor(std::string* out,
                   const CPDF_Object* value,
                   const char* name,
                   Budget* budget,
                   bool* cut) {
  if (!value || !value->IsString()) {
    return;
  }
  AppendNextKey(out, name);
  AppendFileText(out, value->GetString(), kMaxTextBytes, budget, cut);
}

// An array entry that is a name as { "name": "<name>" }, the wrapper within
// the entry's kItemCost and the name charged what it writes; null when
// |budget| cannot take the name.
void AppendArrayName(std::string* out,
                     const ByteString& name,
                     Budget* budget,
                     bool* cut) {
  std::string written;
  inkbar::json::AppendName(&written, name);
  if (budget->Take(written.size())) {
    out->append("{\"name\":");
    out->append(written);
    out->push_back('}');
  } else {
    *cut = true;
    out->append("null");
  }
}

// ,"<kind_key>":"..." and, for a string, a name or an array, ,"<key>":value;
// for a value present as null, ,"<null_key>":true.
void AppendValue(std::string* out,
                 const CPDF_Object* value,
                 const char* kind_key,
                 const char* key,
                 const char* null_key,
                 Budget* budget,
                 bool* cut) {
  AppendNextKey(out, kind_key);
  if (!value || value->IsNull()) {
    out->append("\"none\"");
    if (value) {
      AppendNextKey(out, null_key);
      out->append("true");
    }
    return;
  }
  if (value->IsString()) {
    out->append("\"string\"");
    AppendNextKey(out, key);
    AppendFileText(out, value->GetString(), kMaxTextBytes, budget, cut);
  } else if (value->IsName()) {
    out->append("\"name\"");
    AppendNextKey(out, key);
    AppendFileName(out, value->GetString(), budget, cut);
  } else if (const CPDF_Array* array = value->AsArray()) {
    out->append("\"array\"");
    AppendNextKey(out, key);
    out->push_back('[');
    for (size_t i = 0; i < array->size(); ++i) {
      if (!budget->Take(kItemCost)) {
        *cut = true;
        break;
      }
      if (i > 0) {
        out->push_back(',');
      }
      RetainPtr<const CPDF_Object> entry = array->GetDirectObjectAt(i);
      if (entry && entry->IsString()) {
        AppendFileText(out, entry->GetString(), kMaxTextBytes, budget, cut);
      } else if (entry && entry->IsName()) {
        AppendArrayName(out, entry->GetString(), budget, cut);
      } else {
        out->append("null");
      }
    }
    out->push_back(']');
  } else {
    out->append("\"other\"");
  }
}

// Writes |sources| as a JSON array under |key| in |scripts|, charging the
// key with its quotes, colon and comma.
void AppendKeyedScripts(std::string* scripts,
                        bool* first,
                        const ByteString& key,
                        const std::vector<WideString>& sources,
                        Budget* budget,
                        bool* cut) {
  // A key is a JSON object key, never null: one the budget cannot take is
  // left out with its sources.
  std::string name;
  inkbar::json::AppendName(&name, key);
  if (!budget->Take(name.size() + 4)) {
    *cut = true;
    return;
  }
  if (!*first) {
    scripts->push_back(',');
  }
  scripts->append(name);
  scripts->push_back(':');
  inkbar::report::AppendSources(scripts, sources, budget, cut);
  *first = false;
}

// /AA's JavaScript by key along /Parent from |widget|, and "A" for the
// widget's own /A. For each key the nearest dictionary (the widget first)
// whose action under it holds JavaScript gives the sources: the rule PDF.js
// applies, which the viewer's reader follows today. Each level and each key
// costs |reader| a unit of work.
void AppendWidgetScripts(std::string* out,
                         const CPDF_Dictionary* widget,
                         ScriptReader* reader,
                         bool* cut) {
  std::map<ByteString, RetainPtr<const CPDF_Object>> chains;
  std::set<const CPDF_Dictionary*> seen;
  RetainPtr<const CPDF_Dictionary> level = pdfium::WrapRetain(widget);
  for (int depth = 0; level && depth <= kMaxDepth; ++depth) {
    if (!seen.insert(level.Get()).second) {
      break;
    }
    if (!reader->Work(1)) {
      *cut = true;
      break;
    }
    RetainPtr<const CPDF_Object> aa_object = EntryFor(level.Get(), "AA");
    if (const CPDF_Dictionary* aa =
            aa_object ? aa_object->AsDictionary() : nullptr) {
      for (const auto& [key, chain] : reader->KeysWithScripts(aa, cut)) {
        if (!reader->Work(1)) {
          *cut = true;
          break;
        }
        if (key != "A") {
          chains.try_emplace(key, chain);
        }
      }
    }
    level = level->GetDictFor("Parent");
  }
  RetainPtr<const CPDF_Object> own = EntryFor(widget, "A");
  if (own && !reader->Sources(own.Get(), cut).empty()) {
    chains.emplace("A", own);
  }
  AppendNextKey(out, "scripts");
  out->push_back('{');
  bool first = true;
  for (const auto& [key, chain] : chains) {
    AppendKeyedScripts(out, &first, key, reader->Sources(chain.Get(), cut),
                       reader->budget(), cut);
  }
  out->push_back('}');
}

// A byte string as hex, at most kMaxTextBytes / 2 bytes of it and as many as
// |budget| allows.
void AppendHexBytes(std::string* out,
                    const ByteString& bytes,
                    Budget* budget,
                    bool* cut) {
  const size_t keep =
      std::min({bytes.GetLength(), kMaxTextBytes / 2, budget->left() / 2});
  budget->Take(keep * 2);
  if (keep < bytes.GetLength()) {
    *cut = true;
  }
  AppendHex(out, bytes.First(keep));
}

// ,"fields":[...],"refs":[...] of a /Fields array: an entry written as a
// reference is in "refs", whatever it refers to; one written as a string is
// in "fields"; any other is left out. Each entry is charged kItemCost.
void AppendFieldList(std::string* out,
                     const CPDF_Dictionary* dict,
                     Budget* budget,
                     bool* cut) {
  RetainPtr<const CPDF_Object> fields_object = EntryFor(dict, "Fields");
  const CPDF_Array* fields = fields_object ? fields_object->AsArray() : nullptr;
  std::string names = "[";
  std::string refs = "[";
  for (size_t i = 0; fields && i < fields->size(); ++i) {
    if (!budget->Take(kItemCost)) {
      *cut = true;
      break;
    }
    RetainPtr<const CPDF_Object> entry = fields->GetObjectAt(i);
    if (entry && entry->IsReference()) {
      if (refs.size() > 1) {
        refs.push_back(',');
      }
      AppendRef(&refs, entry.Get());
      continue;
    }
    RetainPtr<const CPDF_Object> value = entry ? entry->GetDirect() : nullptr;
    if (value && value->IsString()) {
      if (names.size() > 1) {
        names.push_back(',');
      }
      AppendFileText(&names, value->GetString(), kMaxTextBytes, budget, cut);
    }
  }
  names.push_back(']');
  refs.push_back(']');
  AppendNextKey(out, "fields");
  out->append(names);
  AppendNextKey(out, "refs");
  out->append(refs);
}

// ,"destination": Dest, as INK_Links_Page writes a destination of this file,
// a named one's bytes cut at kMaxTextBytes / 2; written whole, or null when
// |budget| cannot take it.
void AppendDestination(std::string* out,
                       PageFinder* pages,
                       const CPDF_Object* dest,
                       Budget* budget,
                       bool* cut) {
  AppendNextKey(out, "destination");
  if (dest->IsString() || dest->IsName()) {
    out->append("{\"nameHex\":");
    AppendHexBytes(out, dest->GetString(), budget, cut);
    out->push_back('}');
    return;
  }
  std::string written;
  inkbar::links::AppendLocalDest(&written, pages, dest, cut);
  if (!budget->Take(written.size())) {
    *cut = true;
    out->append("null");
    return;
  }
  out->append(written);
}

// ,"submit":{ "fileKind", "file", "specFile", "specUnicodeFile", "fields",
// "refs", "flags" } of a SubmitForm action, or null when |budget| cannot take
// its keys. "fileKind" is absent when /F is.
void AppendSubmit(std::string* out,
                  const CPDF_Dictionary* action,
                  Budget* budget,
                  bool* cut) {
  AppendNextKey(out, "submit");
  // The keys, as the entry's kItemCost covers an entry.
  if (!budget->Take(4 * kItemCost)) {
    *cut = true;
    out->append("null");
    return;
  }
  std::string body;
  RetainPtr<const CPDF_Object> file = EntryFor(action, "F");
  if (file) {
    const CPDF_Dictionary* spec = file->AsDictionary();
    AppendNextKey(&body, "fileKind");
    body.append(file->IsString() ? "\"string\""
                : spec           ? "\"spec\""
                                 : "\"other\"");
    if (file->IsString()) {
      AppendNextKey(&body, "file");
      AppendFileText(&body, file->GetString(), kMaxTextBytes, budget, cut);
    }
    for (const auto& [key, name] : {std::pair{"F", "specFile"},
                                    std::pair{"UF", "specUnicodeFile"}}) {
      RetainPtr<const CPDF_Object> entry = EntryFor(spec, key);
      if (entry && entry->IsString()) {
        AppendNextKey(&body, name);
        AppendFileText(&body, entry->GetString(), kMaxTextBytes, budget, cut);
      }
    }
  }
  AppendFieldList(&body, action, budget, cut);
  AppendNextKey(&body, "flags");
  body.append(std::to_string(action->GetIntegerFor("Flags")));
  out->push_back('{');
  out->append(body, 1, std::string::npos);
  out->push_back('}');
}

// "s" and what the action of that kind holds, as keys of an action's object.
void AppendActionKeys(std::string* out,
                      PageFinder* pages,
                      const CPDF_Dictionary* action,
                      Budget* budget,
                      bool* cut) {
  const ByteString s = action->GetNameFor("S");
  AppendKey(out, "s");
  AppendFileName(out, s, budget, cut);
  if (s == "URI") {
    RetainPtr<const CPDF_Object> uri = EntryFor(action, "URI");
    const ByteString bytes = uri && (uri->IsString() || uri->IsName())
                                 ? uri->GetString()
                                 : ByteString();
    AppendNextKey(out, "uriHex");
    AppendHexBytes(out, bytes, budget, cut);
  } else if (s == "Launch" || s == "GoToR") {
    // /F as the file gives it: a string, or a file specification's /F and
    // /UF. No address is built from them.
    RetainPtr<const CPDF_Object> file = EntryFor(action, "F");
    if (file) {
      const CPDF_Dictionary* spec = file->AsDictionary();
      AppendNextKey(out, "fileKind");
      out->append(file->IsString() ? "\"string\""
                  : spec           ? "\"spec\""
                                   : "\"other\"");
      if (file->IsString()) {
        AppendNextKey(out, "fileHex");
        AppendHexBytes(out, file->GetString(), budget, cut);
      }
      for (const auto& [key, name] : {std::pair{"F", "fileSpecFHex"},
                                      std::pair{"UF", "fileSpecUFHex"}}) {
        RetainPtr<const CPDF_Object> entry = EntryFor(spec, key);
        if (entry && entry->IsString()) {
          AppendNextKey(out, name);
          AppendHexBytes(out, entry->GetString(), budget, cut);
        }
      }
    }
  } else if (s == "Named") {
    RetainPtr<const CPDF_Object> name = EntryFor(action, "N");
    AppendNextKey(out, "name");
    AppendFileName(out, name && name->IsName() ? name->GetString() : ByteString(),
                   budget, cut);
  } else if (s == "ResetForm") {
    AppendFieldList(out, action, budget, cut);
    AppendNextKey(out, "flags");
    out->append(std::to_string(action->GetIntegerFor("Flags")));
  } else if (s == "GoTo") {
    if (RetainPtr<const CPDF_Object> d = EntryFor(action, "D")) {
      AppendDestination(out, pages, d.Get(), budget, cut);
    }
  } else if (s == "SubmitForm") {
    AppendSubmit(out, action, budget, cut);
  }
}

// ,"next":[...]: the actions of |action|'s /Next chain, depth first (an
// action, then its own /Next, then the next entry of the array that held
// it), each dictionary once, |action| included, and at most kMaxChain of
// them, each written as AppendActionKeys writes one. Absent when the chain
// holds no action. Each action is charged kEntryCost; an array is read at
// most kMaxChain + 1 entries far.
void AppendNextActions(std::string* out,
                       PageFinder* pages,
                       const CPDF_Dictionary* action,
                       Budget* budget,
                       bool* cut) {
  std::set<const CPDF_Object*> seen = {action};
  // The objects still to visit, the next one last.
  std::vector<RetainPtr<const CPDF_Object>> stack;
  const auto push_next = [&](const CPDF_Dictionary* from) {
    RetainPtr<const CPDF_Object> next = EntryFor(from, "Next");
    if (!next) {
      return;
    }
    const CPDF_Array* array = next->AsArray();
    if (!array) {
      stack.push_back(std::move(next));
      return;
    }
    if (!seen.insert(array).second) {
      return;
    }
    const size_t read = std::min(array->size(), inkbar::report::kMaxChain + 1);
    if (read < array->size()) {
      *cut = true;
    }
    for (size_t i = read; i > 0; --i) {
      RetainPtr<const CPDF_Object> entry = array->GetDirectObjectAt(i - 1);
      if (entry) {
        stack.push_back(std::move(entry));
      }
    }
  };
  push_next(action);
  std::string list;
  size_t written = 0;
  while (!stack.empty()) {
    RetainPtr<const CPDF_Object> object = std::move(stack.back());
    stack.pop_back();
    const CPDF_Dictionary* dict = object->AsDictionary();
    if (!dict || !seen.insert(dict).second) {
      continue;
    }
    if (written == inkbar::report::kMaxChain || !budget->Take(kEntryCost)) {
      *cut = true;
      break;
    }
    if (written > 0) {
      list.push_back(',');
    }
    list.push_back('{');
    AppendActionKeys(&list, pages, dict, budget, cut);
    list.push_back('}');
    ++written;
    push_next(dict);
  }
  if (written > 0) {
    AppendNextKey(out, "next");
    out->push_back('[');
    out->append(list);
    out->push_back(']');
  }
}

// The widget's own /A when it is a dictionary, with the actions of its /Next
// chain; else its /Dest, when it has one.
void AppendAction(std::string* out,
                  PageFinder* pages,
                  const CPDF_Dictionary* widget,
                  Budget* budget,
                  bool* cut) {
  RetainPtr<const CPDF_Object> a = EntryFor(widget, "A");
  const CPDF_Dictionary* action = a ? a->AsDictionary() : nullptr;
  if (!action) {
    if (RetainPtr<const CPDF_Object> dest = EntryFor(widget, "Dest")) {
      AppendDestination(out, pages, dest.Get(), budget, cut);
    }
    return;
  }
  AppendNextKey(out, "action");
  out->push_back('{');
  AppendActionKeys(out, pages, action, budget, cut);
  AppendNextActions(out, pages, action, budget, cut);
  out->push_back('}');
}

// ,"action": /Action when it is a name, and the "fields" and "refs" of its
// /Fields, of a /Lock or a /TransformParams dictionary.
void AppendLockKeys(std::string* out,
                    const CPDF_Dictionary* lock,
                    Budget* budget,
                    bool* cut) {
  RetainPtr<const CPDF_Object> action = EntryFor(lock, "Action");
  if (action && action->IsName()) {
    AppendNextKey(out, "action");
    AppendFileName(out, action->GetString(), budget, cut);
  }
  AppendFieldList(out, lock, budget, cut);
}

// { "action", "fields", "refs" } of a /Lock dictionary.
void AppendLock(std::string* out,
                const CPDF_Dictionary* lock,
                Budget* budget,
                bool* cut) {
  std::string body;
  AppendLockKeys(&body, lock, budget, cut);
  out->push_back('{');
  out->append(body, 1, std::string::npos);
  out->push_back('}');
}

// { "references": [ { "method", "action", "fields", "refs", "p" } ] } of a
// signature dictionary: one entry for each entry of /Reference that is a
// dictionary whose /TransformParams is a dictionary, in order. "method" is
// /TransformMethod when it is a name, "action", "fields" and "refs" are
// /TransformParams' as AppendLockKeys writes them, and "p" is its /P when it
// is a number. Each entry is charged kEntryCost.
void AppendReferences(std::string* out,
                      const CPDF_Dictionary* signature,
                      Budget* budget,
                      bool* cut) {
  out->append("{\"references\":[");
  RetainPtr<const CPDF_Object> references = EntryFor(signature, "Reference");
  const CPDF_Array* array = references ? references->AsArray() : nullptr;
  bool first = true;
  for (size_t i = 0; array && i < array->size(); ++i) {
    RetainPtr<const CPDF_Dictionary> reference =
        ToDictionary(array->GetDirectObjectAt(i));
    RetainPtr<const CPDF_Object> params_object =
        reference ? EntryFor(reference.Get(), "TransformParams") : nullptr;
    const CPDF_Dictionary* params =
        params_object ? params_object->AsDictionary() : nullptr;
    if (!params) {
      continue;
    }
    if (!budget->Take(kEntryCost)) {
      *cut = true;
      break;
    }
    std::string body;
    RetainPtr<const CPDF_Object> method =
        EntryFor(reference.Get(), "TransformMethod");
    if (method && method->IsName()) {
      AppendNextKey(&body, "method");
      AppendFileName(&body, method->GetString(), budget, cut);
    }
    AppendLockKeys(&body, params, budget, cut);
    if (const CPDF_Number* p = ToNumber(EntryFor(params, "P").Get())) {
      AppendNextKey(&body, "p");
      AppendNumber(&body, p);
    }
    if (!first) {
      out->push_back(',');
    }
    first = false;
    out->push_back('{');
    out->append(body, 1, std::string::npos);
    out->push_back('}');
  }
  out->append("]}");
}

// ,"defaultAppearanceFont": the /BaseFont of the font the widget's /DA names
// in its first Tf, /DA read as CPDF_DefaultAppearance reads it (along
// /Parent, then /AcroForm's), through the widget's own /DR, then
// /AcroForm's.
void AppendWidgetFont(std::string* out,
                      CPDF_Document* doc,
                      const CPDF_Dictionary* widget,
                      Budget* budget,
                      bool* cut) {
  const CPDF_Dictionary* root = doc->GetRoot();
  RetainPtr<const CPDF_Dictionary> acro_form =
      root ? ToDictionary(root->GetDirectObjectFor("AcroForm")) : nullptr;
  std::optional<CPDF_DefaultAppearance::FontNameAndSize> font =
      CPDF_DefaultAppearance(widget, acro_form.Get()).GetFont();
  if (!font.has_value() || font->name.IsEmpty()) {
    return;
  }
  std::optional<ByteString> base =
      inkbar::report::BaseFontFor(doc, widget, font->name);
  if (base.has_value()) {
    AppendNextKey(out, "defaultAppearanceFont");
    AppendFileName(out, base.value(), budget, cut);
  }
}

// An array's text strings as Text, its names as { "name": "<name>" }, each
// other entry null, at most
// kMaxNumbers entries and as many as |budget| allows; null for no array.
void AppendTexts(std::string* out,
                 const CPDF_Array* array,
                 Budget* budget,
                 bool* cut) {
  if (!array) {
    out->append("null");
    return;
  }
  out->push_back('[');
  for (size_t i = 0; i < array->size(); ++i) {
    if (i == kMaxNumbers || !budget->Take(kItemCost)) {
      *cut = true;
      break;
    }
    if (i > 0) {
      out->push_back(',');
    }
    RetainPtr<const CPDF_Object> entry = array->GetDirectObjectAt(i);
    if (entry && entry->IsString()) {
      AppendFileText(out, entry->GetString(), kMaxTextBytes, budget, cut);
    } else if (entry && entry->IsName()) {
      AppendArrayName(out, entry->GetString(), budget, cut);
    } else {
      out->append("null");
    }
  }
  out->push_back(']');
}

// ,"t": the dictionary's own /T, present when the key is (as PDF.js's has()
// and "hasT" read it): Text when it is a string, null when it is anything
// else, null and a reference to an object the file lacks included. And
// ,"parentIsWalkParent":false when its /Parent is not the dictionary
// |walk_parent| (null for an entry of /Fields, whose /Parent should be
// absent).
void AppendNameFacts(std::string* out,
                     const CPDF_Dictionary* dict,
                     const CPDF_Dictionary* walk_parent,
                     Budget* budget,
                     bool* cut) {
  if (dict->KeyExist("T")) {
    AppendNextKey(out, "t");
    RetainPtr<const CPDF_Object> t = dict->GetDirectObjectFor("T");
    if (t && t->IsString()) {
      AppendFileText(out, t->GetString(), kMaxTextBytes, budget, cut);
    } else {
      out->append("null");
    }
  }
  if (dict->GetDictFor("Parent").Get() != walk_parent) {
    AppendNextKey(out, "parentIsWalkParent");
    out->append("false");
  }
}

// What one entry of /Kids or /Fields writes besides its "t" text, which is
// charged what it writes: at most 123 bytes ({"ref":[n,g]} with two 10-digit
// numbers, the three booleans, the "t" key with the quotes or the bytes
// wrapper around its text, "parentIsWalkParent":false and a comma).
constexpr size_t kKidCost = 4 * kItemCost;

// { "ref": [n, g] | null, "dictionary": bool, "hasT": bool, "hasKids": bool,
//   "t": Text | null, "parentIsWalkParent": false } for an entry of the /Kids
// of |container|, or of /Fields when |container| is null.
void AppendKid(std::string* out,
               const CPDF_Object* entry,
               const CPDF_Dictionary* container,
               Budget* budget,
               bool* cut) {
  out->append("{\"ref\":");
  AppendRef(out, entry);
  RetainPtr<const CPDF_Object> target = entry ? entry->GetDirect() : nullptr;
  const CPDF_Dictionary* kid = target ? target->AsDictionary() : nullptr;
  AppendNextKey(out, "dictionary");
  out->append(Boolean(kid));
  if (kid) {
    AppendNextKey(out, "hasT");
    out->append(Boolean(kid->KeyExist("T")));
    AppendNextKey(out, "hasKids");
    out->append(Boolean(kid->KeyExist("Kids")));
    AppendNameFacts(out, kid, container, budget, cut);
  }
  out->push_back('}');
}

// The entries of |container|'s /Kids, or of /Fields when it is null, as
// AppendKid writes them, at most kMaxFields and as many as |budget| allows.
void AppendKids(std::string* out,
                const CPDF_Array* kids,
                const CPDF_Dictionary* container,
                Budget* budget,
                bool* cut) {
  out->push_back('[');
  for (size_t i = 0; kids && i < kids->size(); ++i) {
    if (i == kMaxFields || !budget->Take(kKidCost)) {
      *cut = true;
      break;
    }
    if (i > 0) {
      out->push_back(',');
    }
    AppendKid(out, kids->GetObjectAt(i).Get(), container, budget, cut);
    if (budget->spent()) {
      *cut = true;
      break;
    }
  }
  out->push_back(']');
}

// "rotate": |dict|'s own /Rotate when it has one, a number or null. PDF.js
// takes a widget's or a container's rotation from it when the dictionary has
// no /MK.
void AppendRotate(std::string* out, const CPDF_Dictionary* dict) {
  RetainPtr<const CPDF_Object> rotate = EntryFor(dict, "Rotate");
  if (rotate) {
    AppendNextKey(out, "rotate");
    AppendNumber(out, ToNumber(rotate.Get()));
  }
}

// "borderColor" (/MK /BC), "backgroundColor" (/MK /BG), "rotation" (/MK /R)
// and "caption" (/MK /CA) of |dict|'s own /MK, each when present.
void AppendMk(std::string* out,
              const CPDF_Dictionary* dict,
              Budget* budget,
              bool* cut) {
  RetainPtr<const CPDF_Object> mk_object = EntryFor(dict, "MK");
  const CPDF_Dictionary* mk = mk_object ? mk_object->AsDictionary() : nullptr;
  if (!mk) {
    return;
  }
  for (const auto& [key, name] :
       {std::pair{"BC", "borderColor"}, std::pair{"BG", "backgroundColor"}}) {
    RetainPtr<const CPDF_Object> colour = EntryFor(mk, key);
    if (const CPDF_Array* array = colour ? colour->AsArray() : nullptr) {
      AppendNextKey(out, name);
      AppendNumbers(out, array, kMaxNumbers, budget, cut);
    }
  }
  if (const CPDF_Number* r = ToNumber(EntryFor(mk, "R").Get())) {
    AppendNextKey(out, "rotation");
    AppendNumber(out, r);
  }
  AppendTextFor(out, EntryFor(mk, "CA").Get(), "caption", budget, cut);
}

// /I's entries as numbers, or null when it is not an array.
void AppendIndices(std::string* out,
                   const CPDF_Object* indices,
                   Budget* budget,
                   bool* cut) {
  if (const CPDF_Array* array = indices->AsArray()) {
    AppendNumbers(out, array, kMaxNumbers, budget, cut);
  } else {
    out->append("null");
  }
}

// Returns whether it cut anything.
bool AppendWidget(std::string* out,
                  PageFinder* pages,
                  const CPDF_FormControl* control,
                  const CPDF_Dictionary* field_dict,
                  bool toggle,
                  bool choice,
                  const Places& places,
                  ScriptReader* reader) {
  Budget* budget = reader->budget();
  const CPDF_Dictionary* widget = control->GetWidgetDict().Get();
  bool cut = false;
  out->push_back('{');
  AppendKey(out, "page");
  const auto place = places.find(widget);
  out->append(std::to_string(place != places.end() ? place->second.first
                                                   : -1));
  AppendNextKey(out, "annotIndex");
  out->append(std::to_string(place != places.end() ? place->second.second
                                                   : -1));
  AppendObjectNumber(out, widget);
  inkbar::report::AppendRect(out, widget);
  AppendNextKey(out, "flags");
  out->append(std::to_string(widget->GetIntegerFor("F")));
  inkbar::report::AppendAppearance(out, widget, budget, &cut);
  if (toggle) {
    AppendNextKey(out, "onState");
    AppendFileName(out, control->GetOnStateName(), budget, &cut);
    AppendNextKey(out, "exportValue");
    // The bytes CPDF_FormControl::GetExportValue() decodes, of which only
    // the start of a long string is read.
    const CPDF_FormField* field = control->GetField();
    ByteString on = control->GetOnStateName();
    RetainPtr<const CPDF_Array> opt = ToArray(field->GetFieldAttr("Opt"));
    if (opt) {
      on = opt->GetByteStringAt(field->GetControlIndex(control));
    }
    AppendDecodedText(out, on.IsEmpty() ? ByteString("Yes") : on,
                      kMaxTextBytes, budget, &cut);
  }
  inkbar::report::AppendBorder(out, widget, budget, &cut);
  AppendMk(out, widget, budget, &cut);
  AppendRotate(out, widget);
  if (toggle && field_dict != widget) {
    // The widget's own /Opt, where PDF.js starts its lookup.
    RetainPtr<const CPDF_Object> own = EntryFor(widget, "Opt");
    if (own) {
      AppendNextKey(out, "opt");
      AppendTexts(out, own->AsArray(), budget, &cut);
    }
  }
  if (choice && field_dict != widget) {
    // The widget's own /I, which PDF.js reads from the widget alone.
    RetainPtr<const CPDF_Object> own = EntryFor(widget, "I");
    if (own) {
      AppendNextKey(out, "selectedIndices");
      AppendIndices(out, own.Get(), budget, &cut);
    }
  }
  if (const CPDF_Number* q = ToNumber(
          CPDF_FormField::GetFieldAttrForDict(widget, "Q").Get())) {
    AppendNextKey(out, "q");
    AppendNumber(out, q);
  }
  AppendTextFor(out, EntryFor(widget, "TU").Get(), "tooltip", budget, &cut);
  AppendTextFor(out, CPDF_FormField::GetFieldAttrForDict(widget, "DA").Get(),
                "da", budget, &cut);
  if (EntryFor(widget, "PMD")) {
    AppendNextKey(out, "pmd");
    out->append("true");
  }
  if (CPDF_FormField::GetFieldAttrForDict(widget, "PMD")) {
    AppendNextKey(out, "paperMetadataInherited");
    out->append("true");
  }
  for (const auto& [key, name] : {std::pair{"V", "valueName"},
                                  std::pair{"DV", "defaultValueName"}}) {
    RetainPtr<const CPDF_Object> value =
        CPDF_FormField::GetFieldAttrForDict(widget, key);
    if (value && value->IsName()) {
      AppendNextKey(out, name);
      AppendFileName(out, value->GetString(), budget, &cut);
    }
  }
  AppendWidgetFont(out, pages->doc(), widget, budget, &cut);
  AppendWidgetScripts(out, widget, reader, &cut);
  AppendAction(out, pages, widget, budget, &cut);
  if (cut) {
    AppendNextKey(out, "truncated");
    out->append("true");
  }
  out->push_back('}');
  return cut;
}

// The text of entry |index| of /Opt, or of that entry's own entry |sub| when
// it is an array, as CPDF_FormField::GetOptionValue() and GetOptionLabel()
// read it: a string's, and empty for anything else. Only the start of a long
// string is read.
void AppendOption(std::string* out,
                  const CPDF_Array* options,
                  size_t index,
                  size_t sub,
                  Budget* budget,
                  bool* cut) {
  RetainPtr<const CPDF_Object> option =
      options ? options->GetDirectObjectAt(index) : nullptr;
  if (const CPDF_Array* pair = option ? option->AsArray() : nullptr) {
    option = pair->GetDirectObjectAt(sub);
  }
  const CPDF_String* string = option ? option->AsString() : nullptr;
  AppendDecodedText(out, string ? string->GetString() : ByteString(),
                    kMaxTextBytes, budget, cut);
}

// Writes as much of the field as |budget| allows, and says "truncated" when
// it cut anything; returns whether it did.
bool AppendField(std::string* out,
                 PageFinder* pages,
                 CPDF_FormField* field,
                 bool recovered,
                 const Places& places,
                 const FieldWalk& walk,
                 ScriptReader* reader) {
  Budget* budget = reader->budget();
  const CPDF_Dictionary* dict = field->GetFieldDict().Get();
  bool cut = false;
  out->push_back('{');
  AppendKey(out, "name");
  AppendWideText(out, field->GetFullName(), kMaxTextBytes, budget, &cut);
  AppendObjectNumber(out, dict);
  AppendNextKey(out, "origin");
  out->append(recovered ? "\"recovered\"" : "\"acroform\"");
  const CPDF_FormField::Type type = field->GetType();
  AppendNextKey(out, "kind");
  out->push_back('"');
  out->append(KindOf(type));
  out->push_back('"');
  AppendNextKey(out, "flags");
  out->append(std::to_string(field->GetFieldFlags()));
  AppendValue(out, CPDF_FormField::GetFieldAttrForDict(dict, "V").Get(),
              "valueKind", "value", "valueNull", budget, &cut);
  AppendValue(out, CPDF_FormField::GetFieldAttrForDict(dict, "DV").Get(),
              "defaultValueKind", "defaultValue", "defaultValueNull", budget,
              &cut);
  // /I, inherited as /V is, from the same dictionaries.
  RetainPtr<const CPDF_Object> selected =
      CPDF_FormField::GetFieldAttrForDict(dict, "I");
  if (selected && !selected->IsNull()) {
    AppendNextKey(out, "selectedIndices");
    AppendIndices(out, selected.Get(), budget, &cut);
    AppendNextKey(out, "selectedIndicesOwn");
    out->append(Boolean(EntryFor(dict, "I") != nullptr));
  }
  if (type == CPDF_FormField::kComboBox || type == CPDF_FormField::kListBox) {
    AppendNextKey(out, "options");
    out->push_back('[');
    RetainPtr<const CPDF_Array> options =
        ToArray(CPDF_FormField::GetFieldAttrForDict(dict, "Opt"));
    const int count = field->CountOptions();
    for (int i = 0; i < count; ++i) {
      if (!budget->Take(kItemCost)) {
        cut = true;
        break;
      }
      if (i > 0) {
        out->push_back(',');
      }
      out->push_back('{');
      AppendKey(out, "exportValue");
      AppendOption(out, options.Get(), i, 0, budget, &cut);
      AppendNextKey(out, "displayValue");
      AppendOption(out, options.Get(), i, 1, budget, &cut);
      out->push_back('}');
    }
    out->push_back(']');
  }
  if (type == CPDF_FormField::kText || type == CPDF_FormField::kRichText ||
      type == CPDF_FormField::kFile) {
    const int max_len = field->GetMaxLen();
    if (max_len != 0) {
      AppendNextKey(out, "maxLength");
      out->append(std::to_string(max_len));
    }
  }
  if (type == CPDF_FormField::kListBox) {
    if (const CPDF_Number* ti = ToNumber(
            CPDF_FormField::GetFieldAttrForDict(dict, "TI").Get())) {
      AppendNextKey(out, "topIndex");
      out->append(std::to_string(ti->GetInteger()));
    }
  }
  AppendTextFor(out, EntryFor(dict, "TU").Get(), "tooltip", budget, &cut);
  const bool toggle = type == CPDF_FormField::kCheckBox ||
                      type == CPDF_FormField::kRadioButton;
  const bool choice =
      type == CPDF_FormField::kComboBox || type == CPDF_FormField::kListBox;
  if (toggle) {
    // /Opt as the file gives it, inherited as /V is.
    RetainPtr<const CPDF_Object> opt =
        CPDF_FormField::GetFieldAttrForDict(dict, "Opt");
    if (opt && !opt->IsNull()) {
      AppendNextKey(out, "opt");
      AppendTexts(out, opt->AsArray(), budget, &cut);
    }
  }
  // A certificate signature's references, and the field's own /Lock.
  RetainPtr<const CPDF_Object> ft =
      CPDF_FormField::GetFieldAttrForDict(dict, "FT");
  RetainPtr<const CPDF_Object> signature = EntryFor(dict, "V");
  if (ft && ft->IsName() && ft->GetString() == "Sig" && signature &&
      signature->IsDictionary()) {
    AppendNextKey(out, "signature");
    AppendReferences(out, signature->AsDictionary(), budget, &cut);
  }
  RetainPtr<const CPDF_Object> lock = EntryFor(dict, "Lock");
  if (lock && lock->IsDictionary()) {
    AppendNextKey(out, "lock");
    AppendLock(out, lock->AsDictionary(), budget, &cut);
  }
  const auto walked = walk.index.find(dict);
  if (walked != walk.index.end()) {
    AppendNextKey(out, "walkIndex");
    out->append(std::to_string(walked->second));
    AppendNameFacts(out, dict, walk.parent[walked->second], budget, &cut);
  }
  AppendNextKey(out, "widgets");
  out->push_back('[');
  const int controls = field->CountControls();
  bool first = true;
  for (int i = 0; i < controls; ++i) {
    const CPDF_FormControl* control = field->GetControl(i);
    if (!control) {
      continue;
    }
    if (!budget->Take(kEntryCost)) {
      cut = true;
      break;
    }
    if (!first) {
      out->push_back(',');
    }
    first = false;
    // A field with a cut widget is cut too.
    if (AppendWidget(out, pages, control, dict, toggle, choice, places,
                     reader)) {
      cut = true;
    }
  }
  out->push_back(']');
  cut = cut || budget->spent();
  if (cut) {
    AppendNextKey(out, "truncated");
    out->append("true");
  }
  out->push_back('}');
  return cut;
}

// The index of each page dictionary, read the first time one is asked for.
class Pages {
 public:
  explicit Pages(CPDF_Document* doc) : doc_(doc) {}
  // -1 when |page| is not a page of the document.
  int IndexOf(const CPDF_Dictionary* page) {
    if (!loaded_) {
      loaded_ = true;
      const int count = doc_->GetPageCount();
      for (int i = 0; i < count; ++i) {
        RetainPtr<const CPDF_Dictionary> dict = doc_->GetPageDictionary(i);
        if (dict) {
          index_.try_emplace(dict.Get(), i);
        }
      }
    }
    const auto it = index_.find(page);
    return it != index_.end() ? it->second : -1;
  }

 private:
  CPDF_Document* const doc_;
  bool loaded_ = false;
  std::map<const CPDF_Dictionary*, int> index_;
};

// A dictionary of the walk that has a /Kids array: its name and own /T, its
// place in the walk and in "fields", its /Subtype, /Kids, /MK, /P and
// scripts. Returns whether it cut anything.
bool AppendGroup(std::string* out,
                 const FieldWalk& walk,
                 size_t walk_index,
                 int field_index,
                 Pages* pages,
                 ScriptReader* reader) {
  Budget* budget = reader->budget();
  const CPDF_Dictionary* dict = walk.order[walk_index].Get();
  bool cut = false;
  out->push_back('{');
  AppendKey(out, "name");
  AppendWideText(out, CPDF_FormField::GetFullNameForDict(dict), kMaxTextBytes,
                 budget, &cut);
  AppendObjectNumber(out, dict);
  AppendNextKey(out, "walkIndex");
  out->append(std::to_string(walk_index));
  if (field_index >= 0) {
    AppendNextKey(out, "field");
    out->append(std::to_string(field_index));
  }
  AppendNameFacts(out, dict, walk.parent[walk_index], budget, &cut);
  RetainPtr<const CPDF_Object> subtype = EntryFor(dict, "Subtype");
  if (subtype && subtype->IsName()) {
    AppendNextKey(out, "subtype");
    AppendFileName(out, subtype->GetString(), budget, &cut);
  }
  AppendNextKey(out, "kids");
  RetainPtr<const CPDF_Object> kids = EntryFor(dict, "Kids");
  AppendKids(out, kids ? kids->AsArray() : nullptr, dict, budget, &cut);
  AppendMk(out, dict, budget, &cut);
  AppendRotate(out, dict);
  if (RetainPtr<const CPDF_Object> p = EntryFor(dict, "P")) {
    AppendNextKey(out, "page");
    out->append(std::to_string(pages->IndexOf(p->AsDictionary())));
  }
  AppendWidgetScripts(out, dict, reader, &cut);
  cut = cut || budget->spent();
  if (cut) {
    AppendNextKey(out, "truncated");
    out->append("true");
  }
  out->push_back('}');
  return cut;
}

// The JavaScript under each key of |dict| that holds some, as "key":[...]
// pairs; returns whether any did.
bool AppendScriptsByKey(std::string* out,
                        const CPDF_Dictionary* dict,
                        ScriptReader* reader,
                        bool* cut) {
  bool first = true;
  for (const auto& [key, chain] : reader->KeysWithScripts(dict, cut)) {
    if (reader->budget()->spent() || !reader->Work(1)) {
      *cut = true;
      break;
    }
    AppendKeyedScripts(out, &first, key, reader->Sources(chain.Get(), cut),
                       reader->budget(), cut);
  }
  return !first;
}

// The /Names /JavaScript tree in the tree's order, each node, /Names array
// and /Kids array once, at most kMaxNames names and kMaxNames nodes.
void AppendDocumentScripts(std::string* out,
                           const CPDF_Dictionary* tree,
                           ScriptReader* reader,
                           bool* truncated) {
  Budget* budget = reader->budget();
  std::set<const CPDF_Object*> seen;
  std::vector<std::pair<RetainPtr<const CPDF_Dictionary>, int>> stack;
  if (tree) {
    seen.insert(tree);
    stack.emplace_back(pdfium::WrapRetain(tree), 0);
  }
  size_t names = 0;
  size_t nodes = 0;
  bool first = true;
  while (!stack.empty()) {
    RetainPtr<const CPDF_Dictionary> node = std::move(stack.back().first);
    const int depth = stack.back().second;
    stack.pop_back();
    if (++nodes > kMaxNames) {
      *truncated = true;
      return;
    }
    RetainPtr<const CPDF_Array> pairs = node->GetArrayFor("Names");
    if (pairs && !seen.insert(pairs.Get()).second) {
      pairs = nullptr;
    }
    for (size_t i = 0; pairs && i + 1 < pairs->size(); i += 2) {
      if (names++ == kMaxNames || budget->spent()) {
        *truncated = true;
        return;
      }
      RetainPtr<const CPDF_Object> name = pairs->GetDirectObjectAt(i);
      bool cut = false;
      std::string entry_name;
      if (name && name->IsString()) {
        AppendFileText(&entry_name, name->GetString(), kMaxTextBytes, budget,
                       &cut);
      } else {
        entry_name = "null";
      }
      const std::vector<WideString>& sources =
          reader->Sources(pairs->GetObjectAt(i + 1).Get(), &cut);
      for (const WideString& source : sources) {
        // The name is charged again for each source that repeats it.
        if (!budget->Take(kItemCost + entry_name.size())) {
          *truncated = true;
          return;
        }
        const size_t mark = out->size();
        if (!first) {
          out->push_back(',');
        }
        out->append("{\"name\":");
        out->append(entry_name);
        out->append(",\"source\":");
        AppendWideText(out, source, inkbar::report::kMaxScriptBytes, budget,
                       &cut);
        out->push_back('}');
        // A backstop: the budget charges at least what is written.
        if (out->size() > kMaxReportBytes - kClosing) {
          out->resize(mark);
          *truncated = true;
          return;
        }
        first = false;
      }
      *truncated = *truncated || cut;
    }
    RetainPtr<const CPDF_Array> kids = node->GetArrayFor("Kids");
    if (!kids || !seen.insert(kids.Get()).second) {
      continue;
    }
    if (depth + 1 > kMaxDepth) {
      *truncated = true;
      continue;
    }
    // Pushed last first, so the first kid is read next.
    std::vector<RetainPtr<const CPDF_Dictionary>> fresh;
    for (size_t i = 0; i < kids->size(); ++i) {
      RetainPtr<const CPDF_Dictionary> kid = kids->GetDictAt(i);
      if (kid && seen.insert(kid.Get()).second) {
        fresh.push_back(std::move(kid));
      }
    }
    for (auto it = fresh.rbegin(); it != fresh.rend(); ++it) {
      stack.emplace_back(std::move(*it), depth + 1);
    }
  }
}

// One entry of "signatures" for |dict| when /FT, inherited, is the name Sig
// and its own /V or its own /Lock is a dictionary: { "field": full name,
// "signature": Signature, "lock": Lock }, each of the last two as the
// field's own entry writes it and present when the file has it. Charged
// kEntryCost and what it writes. Sets |*truncated| when it cut anything, and
// returns false once the budget is spent: the list ends there.
// |name| gives the full name, or false when it is not read; it is asked only
// of a dictionary listed. A name not read is written empty and cuts the
// entry. A cut entry ends the list, whatever cut it.
template <typename Name>
bool AppendSignature(std::string* out,
                     const Name& name,
                     const CPDF_Dictionary* dict,
                     Budget* budget,
                     bool* first,
                     bool* truncated) {
  RetainPtr<const CPDF_Object> ft =
      CPDF_FormField::GetFieldAttrForDict(dict, "FT");
  if (!ft || !ft->IsName() || ft->GetString() != "Sig") {
    return true;
  }
  RetainPtr<const CPDF_Object> signature = EntryFor(dict, "V");
  RetainPtr<const CPDF_Object> lock = EntryFor(dict, "Lock");
  const bool has_signature = signature && signature->IsDictionary();
  const bool has_lock = lock && lock->IsDictionary();
  if (!has_signature && !has_lock) {
    return true;
  }
  if (!budget->Take(kEntryCost)) {
    *truncated = true;
    return false;
  }
  const size_t mark = out->size();
  bool cut = false;
  if (!*first) {
    out->push_back(',');
  }
  out->push_back('{');
  AppendKey(out, "field");
  WideString full_name;
  const bool named = name(&full_name);
  cut = !named;
  AppendWideText(out, full_name, kMaxTextBytes, budget, &cut);
  if (has_signature) {
    AppendNextKey(out, "signature");
    AppendReferences(out, signature->AsDictionary(), budget, &cut);
  }
  if (has_lock) {
    AppendNextKey(out, "lock");
    AppendLock(out, lock->AsDictionary(), budget, &cut);
  }
  cut = cut || budget->spent();
  if (cut) {
    AppendNextKey(out, "truncated");
    out->append("true");
  }
  out->push_back('}');
  // The budget charges at least what is written; this is a backstop.
  if (out->size() > kMaxReportBytes / 2) {
    out->resize(mark);
    *truncated = true;
    return false;
  }
  *first = false;
  *truncated = *truncated || cut;
  // A cut entry ends the list.
  return !cut;
}

}  // namespace

extern "C" {

char* INK_Form(FPDF_DOCUMENT doc) {
  ScopedFPDFDocumentView view(doc);
  CPDF_Document* pdf = view.Get();
  if (!pdf) {
    return nullptr;
  }
  const CPDF_Dictionary* root = pdf->GetRoot();
  RetainPtr<const CPDF_Dictionary> acro_form =
      root ? root->GetDictFor("AcroForm") : nullptr;
  std::string out = "{\"kind\":";
  out.append(!acro_form                 ? "\"none\""
             : acro_form->KeyExist("XFA") ? "\"xfa\""
                                          : "\"acroform\"");
  AppendNextKey(&out, "needAppearances");
  out.append(Boolean(acro_form &&
                     acro_form->GetBooleanFor("NeedAppearances", false)));
  bool truncated = false;
  // Half the report for /AcroForm's own keys and the fields, the rest for
  // /CO and the closing keys, so /CO always fits.
  Budget budget(kMaxReportBytes / 2);
  ScriptReader reader(&budget);
  PageFinder finder(pdf);
  AppendTextFor(&out, EntryFor(acro_form.Get(), "DA").Get(), "da", &budget,
                &truncated);
  if (const CPDF_Number* q = ToNumber(EntryFor(acro_form.Get(), "Q").Get())) {
    AppendNextKey(&out, "q");
    AppendNumber(&out, q);
  }
  // /Perms /DocMDP, a signature dictionary.
  RetainPtr<const CPDF_Object> perms = EntryFor(root, "Perms");
  RetainPtr<const CPDF_Object> doc_mdp =
      perms && perms->IsDictionary() ? EntryFor(perms->AsDictionary(), "DocMDP")
                                     : nullptr;
  if (doc_mdp && doc_mdp->IsDictionary()) {
    AppendNextKey(&out, "docMdp");
    AppendReferences(&out, doc_mdp->AsDictionary(), &budget, &truncated);
  }

  const FieldTree tree = WalkFieldTree(
      acro_form ? acro_form->GetArrayFor("Fields").Get() : nullptr);
  truncated = truncated || tree.too_deep;
  size_t reconciled = 0;
  NameCost names;
  bool names_fit = true;
  const Places places =
      SweepPlaces(pdf, tree.seen, &reconciled, &names, &names_fit);
  RetainPtr<const CPDF_Array> root_fields =
      acro_form ? acro_form->GetArrayFor("Fields") : nullptr;
  // For a form too large to load the walk gives only the signatures of its
  // first 50,000 dictionaries; "tooLarge" says so, and "truncated" does not.
  const FieldWalk walk = WalkFields(root_fields.Get());
  // PDFium reads the full name of every field it loads, as it adds the
  // field, and the report reads each again.
  for (size_t i = 0; i < walk.order.size() && names_fit; ++i) {
    names_fit = names.Take(walk.order[i].Get());
  }
  // PDFium's field tree takes time that grows with the square of what it
  // loads, about 19 s for 50,000 fields, so above that it is not loaded; nor
  // is it when the names of what it would load cost more than the allowance.
  const bool too_large = tree.too_many ||
                         tree.seen.size() + reconciled > kMaxFields ||
                         !names_fit;
  // The names read from here on, of signatures a form too large gives and of
  // /CO's entries, have the allowance again.
  names.Refill();
  truncated = truncated || (walk.cut && !too_large);
  // As EPDFForm_LoadModel: the declared tree, then the page sweep.
  std::unique_ptr<CPDF_InteractiveForm> form;
  std::set<const CPDF_Dictionary*> declared;
  size_t count = 0;
  if (!too_large) {
    form = std::make_unique<CPDF_InteractiveForm>(pdf);
    declared = epdf::CollectFieldDicts(*form);
    epdf::SweepPageWidgets(pdf, form.get());
    count = epdf::CountFormFields(*form);
  }

  // Every signature field with a value or a lock, ahead of the fields and
  // charged first, so a form whose fields pass the budget still gives them:
  // the fields of PDFium's form, or for a form too large to load, the
  // dictionaries of the walk.
  AppendNextKey(&out, "signatures");
  out.push_back('[');
  {
    bool first = true;
    bool stop = false;
    for (size_t i = 0; i < count && !stop; ++i) {
      CPDF_FormField* field = form->GetField(i, WideString());
      if (field) {
        stop = !AppendSignature(
            &out,
            [field](WideString* name) {
              *name = field->GetFullName();
              return true;
            },
            field->GetFieldDict().Get(), &budget, &first, &truncated);
      }
    }
    for (size_t i = 0; too_large && i < walk.order.size() && !stop; ++i) {
      const CPDF_Dictionary* dict = walk.order[i].Get();
      stop = !AppendSignature(
          &out,
          [dict, &names](WideString* name) {
            if (!names.Take(dict)) {
              return false;
            }
            *name = CPDF_FormField::GetFullNameForDict(dict);
            return true;
          },
          dict, &budget, &first, &truncated);
    }
  }
  out.push_back(']');

  AppendNextKey(&out, "fields");
  out.push_back('[');
  // Each written field's index in "fields", by its full name: at most
  // kMaxNamesBytes of names, at 4 bytes a character.
  std::map<WideString, int> index_of;
  std::string groups = "[";
  if (!too_large) {
    int written = 0;
    // Each written field's dictionary and its index in "fields".
    std::map<const CPDF_Dictionary*, int> field_index;
    for (size_t i = 0; i < count; ++i) {
      CPDF_FormField* field = form->GetField(i, WideString());
      if (!field) {
        continue;
      }
      if (static_cast<size_t>(written) == kMaxFields ||
          !budget.Take(kEntryCost)) {
        truncated = true;
        break;
      }
      const size_t mark = out.size();
      if (written > 0) {
        out.push_back(',');
      }
      const CPDF_Dictionary* dict = field->GetFieldDict().Get();
      // A cut field cuts the report.
      if (AppendField(&out, &finder, field, !declared.count(dict), places, walk,
                      &reader)) {
        truncated = true;
      }
      // The budget charges at least what is written; this is a backstop.
      if (out.size() > kMaxReportBytes / 2) {
        out.resize(mark);
        truncated = true;
        break;
      }
      index_of.try_emplace(field->GetFullName(), written);
      field_index.try_emplace(dict, written);
      ++written;
      // A field the budget cut ends the list.
      if (budget.spent()) {
        truncated = true;
        break;
      }
    }

    // Every dictionary of the walk with a /Kids array, in walk order.
    Pages pages(pdf);
    bool first_group = true;
    for (size_t i = 0; i < walk.order.size() && !budget.spent(); ++i) {
      const CPDF_Dictionary* dict = walk.order[i].Get();
      RetainPtr<const CPDF_Object> kids = EntryFor(dict, "Kids");
      if (!kids || !kids->IsArray()) {
        continue;
      }
      const auto field = field_index.find(dict);
      if (!budget.Take(kEntryCost)) {
        truncated = true;
        break;
      }
      const size_t mark = groups.size();
      if (!first_group) {
        groups.push_back(',');
      }
      if (AppendGroup(&groups, walk, i,
                      field != field_index.end() ? field->second : -1, &pages,
                      &reader)) {
        truncated = true;
      }
      // The budget charges at least what is written; this is a backstop.
      if (out.size() + groups.size() > kMaxReportBytes / 2) {
        groups.resize(mark);
        truncated = true;
        break;
      }
      first_group = false;
    }
  }
  out.push_back(']');
  groups.push_back(']');
  AppendNextKey(&out, "groups");
  out.append(groups);
  // /Fields itself, so a reader can walk from the root; [] for a refused
  // form, as "groups".
  AppendNextKey(&out, "fieldsRoot");
  {
    const size_t mark = out.size();
    AppendKids(&out, too_large ? nullptr : root_fields.Get(), nullptr,
               &budget, &truncated);
    // The budget charges at least what is written; this is a backstop.
    if (out.size() > kMaxReportBytes / 2) {
      out.resize(mark);
      out.append("[]");
      truncated = true;
    }
  }
  truncated = truncated || reader.exhausted();

  // Each /CO entry names the field whose full name its dictionary has, as
  // CPDF_InteractiveForm::GetFieldInCalculationOrder finds it. An entry costs
  // at most 2 * kItemCost: kMaxFields of them fit in what is left.
  AppendNextKey(&out, "calculationOrder");
  out.push_back('[');
  std::string refs = "[";
  RetainPtr<const CPDF_Array> co =
      acro_form ? acro_form->GetArrayFor("CO") : nullptr;
  for (size_t i = 0; co && i < co->size(); ++i) {
    if (i == kMaxFields) {
      truncated = true;
      break;
    }
    if (i > 0) {
      out.push_back(',');
      refs.push_back(',');
    }
    RetainPtr<const CPDF_Dictionary> entry =
        ToDictionary(co->GetDirectObjectAt(i));
    // No name is read when no field is listed to find by it, nor once the
    // names of the entries have cost the allowance: the entry is -1 then.
    auto it = index_of.end();
    if (entry && !index_of.empty()) {
      if (names.Take(entry.Get())) {
        it = index_of.find(CPDF_FormField::GetFullNameForDict(entry.Get()));
      } else {
        truncated = true;
      }
    }
    out.append(std::to_string(it != index_of.end() ? it->second : -1));
    AppendRef(&refs, co->GetObjectAt(i).Get());
  }
  out.push_back(']');
  refs.push_back(']');
  AppendNextKey(&out, "calculationOrderRefs");
  out.append(refs);

  AppendNextKey(&out, "fieldTreeDepth");
  out.append(std::to_string(tree.deepest));
  AppendNextKey(&out, "fieldTreeRevisits");
  out.append(Boolean(tree.revisits));
  AppendNextKey(&out, "tooLarge");
  out.append(Boolean(too_large));
  AppendNextKey(&out, "truncated");
  out.append(Boolean(truncated));
  out.push_back('}');
  return inkbar::report::Copy(out);
}

char* INK_Scripts(FPDF_DOCUMENT doc) {
  ScopedFPDFDocumentView view(doc);
  CPDF_Document* pdf = view.Get();
  if (!pdf) {
    return nullptr;
  }
  const CPDF_Dictionary* root = pdf->GetRoot();
  bool truncated = false;
  Budget budget(kMaxReportBytes - kClosing);
  ScriptReader reader(&budget);
  std::string out = "{\"document\":[";
  RetainPtr<const CPDF_Dictionary> names =
      root ? root->GetDictFor("Names") : nullptr;
  AppendDocumentScripts(
      &out, names ? names->GetDictFor("JavaScript").Get() : nullptr, &reader,
      &truncated);
  out.append("],\"documentActions\":{");
  std::string actions;
  bool first = true;
  RetainPtr<const CPDF_Object> open = EntryFor(root, "OpenAction");
  const std::vector<WideString>& opening =
      reader.Sources(open.Get(), &truncated);
  if (!opening.empty()) {
    AppendKeyedScripts(&actions, &first, "OpenAction", opening, &budget,
                       &truncated);
  }
  RetainPtr<const CPDF_Object> aa_object = EntryFor(root, "AA");
  if (const CPDF_Dictionary* aa =
          aa_object ? aa_object->AsDictionary() : nullptr) {
    std::string by_key;
    if (AppendScriptsByKey(&by_key, aa, &reader, &truncated)) {
      if (!first) {
        actions.push_back(',');
      }
      actions.append(by_key);
    }
  }
  // A backstop: the budget charges at least what is written.
  if (out.size() + actions.size() > kMaxReportBytes - kClosing) {
    truncated = true;
  } else {
    out.append(actions);
  }
  out.append("},\"pageActions\":[");
  const int page_count = pdf->GetPageCount();
  first = true;
  for (int i = 0; i < page_count && !budget.spent(); ++i) {
    RetainPtr<const CPDF_Dictionary> page = pdf->GetPageDictionary(i);
    RetainPtr<const CPDF_Object> page_aa =
        page ? EntryFor(page.Get(), "AA") : nullptr;
    const CPDF_Dictionary* aa = page_aa ? page_aa->AsDictionary() : nullptr;
    if (!aa) {
      continue;
    }
    std::string by_key;
    if (!AppendScriptsByKey(&by_key, aa, &reader, &truncated)) {
      continue;
    }
    if (!budget.Take(kItemCost)) {
      truncated = true;
      break;
    }
    const size_t mark = out.size();
    if (!first) {
      out.push_back(',');
    }
    out.append("{\"page\":");
    out.append(std::to_string(i));
    out.append(",\"scripts\":{");
    out.append(by_key);
    out.append("}}");
    // A backstop: the budget charges at least what is written.
    if (out.size() > kMaxReportBytes - kClosing) {
      out.resize(mark);
      truncated = true;
      break;
    }
    first = false;
  }
  truncated = truncated || budget.spent() || reader.exhausted();
  out.append("],\"truncated\":");
  out.append(Boolean(truncated));
  out.push_back('}');
  return inkbar::report::Copy(out);
}

char* INK_Doc_Facts(FPDF_DOCUMENT doc) {
  ScopedFPDFDocumentView view(doc);
  CPDF_Document* pdf = view.Get();
  if (!pdf) {
    return nullptr;
  }
  CPDF_Parser* parser = pdf->GetParser();
  // /Info as FPDF_GetMetaText reads it, or a direct dictionary in the
  // trailer, which GetInfo() does not read.
  RetainPtr<const CPDF_Dictionary> info = pdf->GetInfo();
  if (!info && parser && parser->GetTrailer()) {
    info = parser->GetTrailer()->GetDictFor("Info");
  }
  std::string out = "{";
  bool cut = false;
  std::string text;
  Budget budget(kMaxReportBytes - kClosing);
  AppendTextFor(&text, EntryFor(info.Get(), "Title").Get(), "title", &budget,
                &cut);
  AppendTextFor(&text, EntryFor(info.Get(), "Author").Get(), "author",
                &budget, &cut);
  // Each key above wrote a leading comma.
  if (!text.empty()) {
    out.append(text, 1, std::string::npos);
    out.push_back(',');
  }
  const bool encrypted = parser && parser->GetEncryptDict();
  AppendKey(&out, "encrypted");
  out.append(Boolean(encrypted));
  AppendNextKey(&out, "openedAs");
  const CPDF_SecurityHandler* security =
      parser ? parser->GetSecurityHandler().Get() : nullptr;
  out.append(!encrypted                              ? "\"none\""
             : security && security->IsOwnerUnlocked() ? "\"owner\""
                                                        : "\"user\"");
  if (cut) {
    AppendNextKey(&out, "truncated");
    out.append("true");
  }
  out.push_back('}');
  return inkbar::report::Copy(out);
}

}  // extern "C"
