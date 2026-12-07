// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Edward Coleridge Smith
//
// See report.h.

#include "inkbar/report.h"

#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <optional>
#include <set>
#include <vector>

#include "core/fpdfapi/parser/cpdf_array.h"
#include "core/fpdfapi/parser/cpdf_dictionary.h"
#include "core/fpdfapi/parser/cpdf_document.h"
#include "core/fpdfapi/parser/cpdf_number.h"
#include "core/fpdfapi/parser/cpdf_object.h"
#include "core/fpdfapi/parser/cpdf_reference.h"
#include "core/fpdfapi/parser/cpdf_stream.h"
#include "core/fpdfapi/parser/cpdf_stream_acc.h"
#include "core/fpdfapi/parser/fpdf_parser_decode.h"
#include "core/fxcodec/image_predictors.h"
#include "core/fxcrt/data_vector.h"
#include "core/fxcrt/fx_extension.h"
#include "core/fxcrt/span.h"
#include "inkbar/json.h"
// Links without a dependency of its own: libembedpdf.a is a complete
// library and bundles the zlib PDFium is built with.
#include "third_party/zlib/zlib.h"

namespace inkbar::report {

namespace {

// Whether |bytes| from |start| are UTF-16 in the byte order given, with every
// surrogate paired.
bool IsUtf16(const ByteString& bytes, size_t start, bool big_endian) {
  if ((bytes.GetLength() - start) % 2 != 0) {
    return false;
  }
  bool want_low = false;
  for (size_t i = start; i < bytes.GetLength(); i += 2) {
    const uint8_t a = static_cast<uint8_t>(bytes[i]);
    const uint8_t b = static_cast<uint8_t>(bytes[i + 1]);
    const uint16_t unit = big_endian ? (a << 8 | b) : (b << 8 | a);
    const bool high = unit >= 0xD800 && unit <= 0xDBFF;
    const bool low = unit >= 0xDC00 && unit <= 0xDFFF;
    if (want_low != low) {
      return false;
    }
    want_low = high;
  }
  return !want_low;
}

// Whether |bytes| from |start| are well-formed UTF-8.
bool IsUtf8(const ByteString& bytes, size_t start) {
  const size_t size = bytes.GetLength();
  size_t i = start;
  while (i < size) {
    const uint8_t c = static_cast<uint8_t>(bytes[i]);
    size_t more = 0;
    uint32_t value = 0;
    uint32_t least = 0;
    if (c < 0x80) {
      ++i;
      continue;
    } else if ((c & 0xE0) == 0xC0) {
      more = 1;
      value = c & 0x1F;
      least = 0x80;
    } else if ((c & 0xF0) == 0xE0) {
      more = 2;
      value = c & 0x0F;
      least = 0x800;
    } else if ((c & 0xF8) == 0xF0) {
      more = 3;
      value = c & 0x07;
      least = 0x10000;
    } else {
      return false;
    }
    if (i + more >= size) {
      return false;
    }
    for (size_t k = 1; k <= more; ++k) {
      const uint8_t next = static_cast<uint8_t>(bytes[i + k]);
      if ((next & 0xC0) != 0x80) {
        return false;
      }
      value = value << 6 | (next & 0x3F);
    }
    if (value < least || value > 0x10FFFF ||
        (value >= 0xD800 && value <= 0xDFFF)) {
      return false;
    }
    i += more + 1;
  }
  return true;
}

// Whether PDFDocEncoding defines every byte of |bytes|.
bool IsPdfDoc(const ByteString& bytes) {
  for (char c : bytes) {
    const uint8_t byte = static_cast<uint8_t>(c);
    if (byte == 0x7F || byte == 0x9F || byte == 0xAD) {
      return false;
    }
  }
  return true;
}

bool IsText(const ByteString& bytes) {
  const size_t size = bytes.GetLength();
  const auto at = [&bytes](size_t i) { return static_cast<uint8_t>(bytes[i]); };
  if (size >= 2 && at(0) == 0xFE && at(1) == 0xFF) {
    return IsUtf16(bytes, 2, true);
  }
  if (size >= 2 && at(0) == 0xFF && at(1) == 0xFE) {
    return IsUtf16(bytes, 2, false);
  }
  if (size >= 3 && at(0) == 0xEF && at(1) == 0xBB && at(2) == 0xBF) {
    return IsUtf8(bytes, 3);
  }
  return IsPdfDoc(bytes);
}

// How many of the first |most| bytes of |bytes| to read as text when it is
// longer: as many as end between characters (not inside a UTF-16 code unit
// or surrogate pair, nor a UTF-8 sequence) and outside a language escape,
// whose opening U+001B is left out with what follows it. The whole length
// when |bytes| is no longer than |most|.
size_t WholeTextPrefix(const ByteString& bytes, size_t most) {
  const pdfium::span<const uint8_t> data = bytes.unsigned_span();
  if (data.size() <= most) {
    return data.size();
  }
  size_t end = most;
  bool inside = false;
  size_t opening = 0;
  const bool big = end >= 2 && data[0] == 0xFE && data[1] == 0xFF;
  const bool little = end >= 2 && data[0] == 0xFF && data[1] == 0xFE;
  if (big || little) {
    end -= end % 2;
    const auto unit = [&data, big](size_t i) {
      return big ? data[i] << 8 | data[i + 1] : data[i + 1] << 8 | data[i];
    };
    if (end >= 4 && unit(end - 2) >= 0xD800 && unit(end - 2) <= 0xDBFF) {
      end -= 2;
    }
    for (size_t i = 2; i + 1 < end; i += 2) {
      if (unit(i) == 0x1B) {
        inside = !inside;
        opening = i;
      }
    }
  } else if (end >= 3 && data[0] == 0xEF && data[1] == 0xBB &&
             data[2] == 0xBF) {
    // |data[end]| is in range: |end| is less than the size.
    while (end > 3 && (data[end] & 0xC0) == 0x80) {
      --end;
    }
    for (size_t i = 3; i < end; ++i) {
      if (data[i] == 0x1B) {
        inside = !inside;
        opening = i;
      }
    }
  }
  return inside ? opening : end;
}

// A zlib inflate stream, ended when it goes out of scope.
struct Inflater {
  Inflater() { started = inflateInit(&z) == Z_OK; }
  ~Inflater() {
    if (started) {
      inflateEnd(&z);
    }
  }
  Inflater(const Inflater&) = delete;
  Inflater& operator=(const Inflater&) = delete;

  z_stream z = {};
  bool started = false;
};

// The first |limit| bytes |raw| inflates to, and in |*more| whether more
// follow. It reads as PDFium's FlateUncompress() does, to the end of the zlib
// stream, the first bad byte or the end of |raw|, so a stream that fits gives
// the bytes PDFium gives; but it stops at |limit| and never holds more.
DataVector<uint8_t> InflateFirst(pdfium::span<const uint8_t> raw,
                                 size_t limit,
                                 bool* more) {
  DataVector<uint8_t> out;
  Inflater inflater;
  if (!inflater.started || raw.empty() || limit == 0) {
    return out;
  }
  z_stream* z = &inflater.z;
  z->next_in = const_cast<Bytef*>(raw.data());
  z->avail_in = static_cast<uInt>(
      std::min<size_t>(raw.size(), std::numeric_limits<uInt>::max()));
  // The buffer doubles up to |limit|. A doubling holds the old buffer and
  // the new one, together under twice |limit|.
  out.resize(std::min(limit, std::max<size_t>(raw.size(), 2048) * 2));
  size_t filled = 0;
  while (true) {
    if (filled == out.size()) {
      if (filled == limit) {
        // Full. One more byte says whether the stream goes on.
        uint8_t next = 0;
        z->next_out = &next;
        z->avail_out = 1;
        inflate(z, Z_SYNC_FLUSH);
        *more = z->avail_out == 0;
        break;
      }
      out.resize(std::min(limit, out.size() * 2));
    }
    pdfium::span<uint8_t> room = pdfium::span(out).subspan(filled);
    const uInt asked = static_cast<uInt>(
        std::min<size_t>(room.size(), std::numeric_limits<uInt>::max()));
    z->next_out = room.data();
    z->avail_out = asked;
    const int result = inflate(z, Z_SYNC_FLUSH);
    filled += asked - z->avail_out;
    if (result != Z_OK || z->avail_out != 0) {
      // The stream ended, went bad or ran out of input.
      break;
    }
  }
  out.resize(filled);
  return out;
}

// No bound on what a filter gives.
constexpr size_t kNoBound = std::numeric_limits<size_t>::max();

// The most bytes a filter PDFium decodes can give for each byte it reads:
// 1,032 for Flate (258 bytes from 2 bits), 4,096 for LZW (a code of 9 bits
// or more gives at most 4,000 bytes), 128 for run lengths (one byte can ask
// for 128), 4 for ASCII85 (a "z" is four bytes), 1 for ASCIIHex and Crypt.
// A predictor never grows its input. 0 for any other name: PDFium takes it
// for an image's filter and stops there, with what it has decoded so far.
size_t Growth(const ByteString& filter) {
  if (filter == "FlateDecode" || filter == "Fl") {
    return 1032;
  }
  if (filter == "LZWDecode" || filter == "LZW") {
    return 4096;
  }
  if (filter == "RunLengthDecode" || filter == "RL") {
    return 128;
  }
  if (filter == "ASCII85Decode" || filter == "A85") {
    return 4;
  }
  if (filter == "ASCIIHexDecode" || filter == "AHx" || filter == "Crypt") {
    return 1;
  }
#if defined(PDF_ENABLE_BROTLI)
  if (filter == "BrotliDecode") {
    return kNoBound;
  }
#endif
  return 0;
}

// The most bytes PDFium's decoding of |decoders| can produce over all its
// stages for |raw_size| stored bytes, each stage taken at the most its filter
// can grow the stage before; nullopt when a stage could pass |limit| or the
// sum would pass |allowance|, which also keeps the sum from wrapping however
// many stages a chain has. A stage may do that much work and leave almost
// nothing (ASCIIHex over 16 MB of spaces), so this, not the result, is what
// a decode costs.
std::optional<size_t> DecodeCost(const DecoderArray& decoders,
                                 size_t raw_size,
                                 size_t limit,
                                 size_t allowance) {
  size_t bound = raw_size;
  size_t cost = 0;
  for (const auto& decoder : decoders) {
    const size_t growth = Growth(decoder.first);
    if (growth == 0) {
      break;
    }
    if (growth == kNoBound || bound > limit / growth) {
      return std::nullopt;
    }
    bound *= growth;
    if (bound > allowance - cost) {
      return std::nullopt;
    }
    cost += bound;
  }
  if (bound > limit) {
    return std::nullopt;
  }
  return cost;
}

// A filter that turns text into bytes and gives no more than 4 for each
// byte it reads.
bool IsAsciiFilter(const ByteString& filter) {
  return filter == "ASCII85Decode" || filter == "A85" ||
         filter == "ASCIIHexDecode" || filter == "AHx";
}

// Whether PDFium inflates a stream with |filter| and |params| and does
// nothing else to it: FlateDecode with no /DecodeParms dictionary, or with
// one PDFium accepts whose /Predictor it reads as none.
bool IsPlainFlate(const ByteString& filter, const CPDF_Object* params) {
  if (filter != "FlateDecode" && filter != "Fl") {
    return false;
  }
  const CPDF_Dictionary* dict = params ? params->AsDictionary() : nullptr;
  if (!dict) {
    return true;
  }
  std::optional<fxcodec::DecodeParams> checked = GetAndCheckDecodeParams(dict);
  return checked.has_value() &&
         fxcodec::GetPredictor(checked.value().predictor) ==
             fxcodec::PredictorType::kNone;
}

}  // namespace

const char* Boolean(bool value) {
  return value ? "true" : "false";
}

void AppendKey(std::string* out, const char* key) {
  out->push_back('"');
  out->append(key);
  out->append("\":");
}

void AppendNextKey(std::string* out, const char* key) {
  out->push_back(',');
  AppendKey(out, key);
}

RetainPtr<const CPDF_Object> EntryFor(const CPDF_Dictionary* dict,
                                      const char* key) {
  if (!dict) {
    return nullptr;
  }
  RetainPtr<const CPDF_Object> object = dict->GetDirectObjectFor(key);
  return object && !object->IsNull() ? object : nullptr;
}

void AppendWideText(std::string* out,
                    const WideString& text,
                    size_t limit,
                    Budget* budget,
                    bool* cut) {
  const size_t room = std::min(limit, budget->left());
  size_t written = 0;
  bool text_cut = false;
  json::AppendText(out, json::CutText(text, room, &written, &text_cut));
  budget->Take(written);
  if (text_cut) {
    *cut = true;
    if (room < limit) {
      budget->Spend();
    }
  }
}

namespace {

// The first bytes of |bytes| that are read as text for |limit| written
// bytes: at most 2 * |limit| + 4, which |limit| written bytes never need more
// than unless language escapes fill the string. A longer string is read to
// there.
ByteString TextStart(const ByteString& bytes, size_t limit) {
  const size_t all = std::numeric_limits<size_t>::max();
  const size_t most = limit <= (all - 4) / 2 ? 2 * limit + 4 : all;
  const size_t read = WholeTextPrefix(bytes, most);
  return read < bytes.GetLength() ? bytes.First(read) : bytes;
}

// Writes the text of |start|, what TextStart() read of a string; |whole|
// says that was all of it.
void AppendTextStart(std::string* out,
                     const ByteString& start,
                     bool whole,
                     size_t limit,
                     Budget* budget,
                     bool* cut) {
  const size_t read = start.GetLength();
  const size_t before = budget->left();
  AppendWideText(out, PDF_DecodeText(start.unsigned_span()), limit, budget,
                 cut);
  if (!whole) {
    *cut = true;
  }
  // A quarter of the bytes read is taken when the text written was less,
  // which only language escapes make it: text without them writes at least
  // that much.
  const size_t taken = before - budget->left();
  if (read / 4 > taken && !budget->Take(read / 4 - taken)) {
    *cut = true;
  }
}

}  // namespace

void AppendDecodedText(std::string* out,
                       const ByteString& bytes,
                       size_t limit,
                       Budget* budget,
                       bool* cut) {
  if (bytes.IsEmpty()) {
    out->append("\"\"");
    return;
  }
  if (budget->left() == 0) {
    // Decode nothing once the budget is spent.
    budget->Spend();
    *cut = true;
    out->append("\"\"");
    return;
  }
  const ByteString start = TextStart(bytes, limit);
  AppendTextStart(out, start, start.GetLength() == bytes.GetLength(), limit,
                  budget, cut);
}

void AppendFileText(std::string* out,
                    const ByteString& bytes,
                    size_t limit,
                    Budget* budget,
                    bool* cut) {
  if (budget->left() == 0) {
    // Decode nothing once the budget is spent.
    budget->Spend();
    *cut = true;
    out->append("\"\"");
    return;
  }
  const ByteString start = TextStart(bytes, limit);
  if (IsText(start)) {
    AppendTextStart(out, start, start.GetLength() == bytes.GetLength(), limit,
                    budget, cut);
    return;
  }
  const size_t room = std::min(limit, budget->left());
  const size_t keep = std::min(bytes.GetLength(), room / 2);
  budget->Take(keep * 2);
  if (keep < bytes.GetLength()) {
    *cut = true;
    if (room < limit) {
      budget->Spend();
    }
  }
  out->append("{\"bytes\":");
  json::AppendHex(out, bytes.First(keep));
  out->push_back('}');
}

void AppendFileName(std::string* out,
                    const ByteString& name,
                    Budget* budget,
                    bool* cut) {
  const size_t mark = out->size();
  json::AppendName(out, name);
  if (!budget->Take(out->size() - mark)) {
    out->resize(mark);
    out->append("null");
    *cut = true;
  }
}

void AppendRef(std::string* out, const CPDF_Object* object) {
  const CPDF_Reference* ref = object ? object->AsReference() : nullptr;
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

void AppendNumber(std::string* out, const CPDF_Number* number) {
  if (!number) {
    out->append("null");
    return;
  }
  if (number->IsInteger()) {
    const int value = number->GetInteger();
    // An unsigned integer past INT_MAX comes back from GetInteger() wrapped
    // negative; its float says it is not.
    if (value < 0 && number->GetNumber() >= 0) {
      out->append(std::to_string(static_cast<uint32_t>(value)));
    } else {
      out->append(std::to_string(value));
    }
    return;
  }
  json::AppendShortestNumber(out, number->GetNumber());
}

void AppendNumbers(std::string* out,
                   const CPDF_Array* array,
                   size_t max,
                   Budget* budget,
                   bool* cut) {
  out->push_back('[');
  const size_t size = array ? array->size() : 0;
  for (size_t i = 0; i < size && i < max; ++i) {
    if (!budget->Take(16)) {
      *cut = true;
      break;
    }
    if (i > 0) {
      out->push_back(',');
    }
    AppendNumber(out, ToNumber(array->GetDirectObjectAt(i).Get()));
  }
  if (size > max) {
    *cut = true;
  }
  out->push_back(']');
}

void AppendNames(std::string* out,
                 const CPDF_Array* array,
                 Budget* budget,
                 bool* cut) {
  out->push_back('[');
  for (size_t i = 0; array && i < array->size(); ++i) {
    const size_t mark = out->size();
    if (i > 0) {
      out->push_back(',');
    }
    RetainPtr<const CPDF_Object> entry = array->GetDirectObjectAt(i);
    if (entry && entry->IsName()) {
      json::AppendName(out, entry->GetString());
    } else {
      out->append("null");
    }
    if (!budget->Take(out->size() - mark)) {
      out->resize(mark);
      *cut = true;
      break;
    }
  }
  out->push_back(']');
}

void AppendRect(std::string* out, const CPDF_Dictionary* dict) {
  RetainPtr<const CPDF_Object> object = EntryFor(dict, "Rect");
  const CPDF_Array* rect = object ? object->AsArray() : nullptr;
  AppendNextKey(out, "rect");
  bool ok = rect && rect->size() == 4;
  if (rect) {
    bool more = false;
    // Four numbers at most: within the entry's own cost.
    Budget room(4 * 16);
    AppendNumbers(out, rect, 4, &room, &more);
    for (size_t i = 0; ok && i < 4; ++i) {
      const CPDF_Number* number = ToNumber(rect->GetDirectObjectAt(i).Get());
      ok = number && std::isfinite(number->GetNumber());
    }
  } else {
    out->append("null");
  }
  AppendNextKey(out, "rectOk");
  out->append(Boolean(ok));
}

void AppendAppearance(std::string* out,
                      const CPDF_Dictionary* dict,
                      Budget* budget,
                      bool* cut) {
  RetainPtr<const CPDF_Object> ap_object = EntryFor(dict, "AP");
  const CPDF_Dictionary* ap = ap_object ? ap_object->AsDictionary() : nullptr;
  RetainPtr<const CPDF_Object> normal = EntryFor(ap, "N");
  const CPDF_Dictionary* states =
      normal && !normal->IsStream() ? normal->AsDictionary() : nullptr;
  RetainPtr<const CPDF_Object> as = EntryFor(dict, "AS");
  const bool has_as = as && as->IsName();
  bool has_appearance = normal && normal->IsStream();
  if (states && has_as) {
    RetainPtr<const CPDF_Object> chosen =
        states->GetDirectObjectFor(as->GetString().AsStringView());
    has_appearance = chosen && chosen->IsStream();
  }
  AppendNextKey(out, "hasAppearance");
  out->append(Boolean(has_appearance));
  AppendNextKey(out, "appearance");
  out->append(normal && normal->IsStream() ? "\"stream\""
              : states                     ? "\"states\""
                                           : "null");
  if (states) {
    AppendNextKey(out, "states");
    out->push_back('[');
    bool first = true;
    CPDF_DictionaryLocker locker(states);
    for (const auto& item : locker) {
      const size_t mark = out->size();
      if (!first) {
        out->push_back(',');
      }
      json::AppendName(out, item.first);
      if (!budget->Take(out->size() - mark)) {
        out->resize(mark);
        *cut = true;
        break;
      }
      first = false;
    }
    out->push_back(']');
  }
  if (has_as) {
    AppendNextKey(out, "as");
    const size_t mark = out->size();
    json::AppendName(out, as->GetString());
    if (!budget->Take(out->size() - mark)) {
      out->resize(mark);
      out->append("null");
      *cut = true;
    }
  }
}

namespace {

// ,"key": the entry's numbers, or null when it is not an array.
void AppendDash(std::string* out,
                const char* key,
                const CPDF_Object* dash,
                Budget* budget,
                bool* cut) {
  AppendNextKey(out, key);
  const CPDF_Array* array = dash ? dash->AsArray() : nullptr;
  if (array) {
    AppendNumbers(out, array, kMaxNumbers, budget, cut);
  } else {
    out->append("null");
  }
}

}  // namespace

void AppendBorder(std::string* out,
                  const CPDF_Dictionary* dict,
                  Budget* budget,
                  bool* cut) {
  RetainPtr<const CPDF_Object> bs_object = EntryFor(dict, "BS");
  if (const CPDF_Dictionary* bs = bs_object ? bs_object->AsDictionary()
                                            : nullptr) {
    AppendNextKey(out, "borderStyle");
    out->push_back('{');
    AppendKey(out, "width");
    AppendNumber(out, ToNumber(EntryFor(bs, "W").Get()));
    AppendNextKey(out, "style");
    RetainPtr<const CPDF_Object> style = EntryFor(bs, "S");
    if (style && style->IsName()) {
      json::AppendName(out, style->GetString());
    } else {
      out->append("null");
    }
    if (RetainPtr<const CPDF_Object> dash = EntryFor(bs, "D")) {
      AppendDash(out, "dash", dash.Get(), budget, cut);
    }
    out->push_back('}');
  }
  RetainPtr<const CPDF_Object> border_object = EntryFor(dict, "Border");
  if (const CPDF_Array* border =
          border_object ? border_object->AsArray() : nullptr) {
    AppendNextKey(out, "border");
    bool more = false;
    Budget room(3 * 16);
    AppendNumbers(out, border, 3, &room, &more);
    if (border->size() > 3) {
      AppendDash(out, "borderDash", border->GetDirectObjectAt(3).Get(),
                 budget, cut);
    }
  }
}

ScriptReader::ScriptReader(Budget* budget) : budget_(budget) {}

ScriptReader::~ScriptReader() = default;

bool ScriptReader::Work(size_t units) {
  if (units > work_left_) {
    work_left_ = 0;
    exhausted_ = true;
    return false;
  }
  work_left_ -= units;
  return true;
}

const WideString& ScriptReader::Text(const CPDF_Object* js, bool* cut) {
  static const WideString* const kEmpty = new WideString();
  if (!js || !(js->IsString() || js->IsStream())) {
    return *kEmpty;
  }
  auto it = decoded_.find(js);
  if (it != decoded_.end()) {
    *cut = *cut || it->second.cut;
    return it->second.text;
  }
  // Decode nothing once the budget or the decoding allowance is spent.
  if (budget_->left() == 0 || decoded_left_ == 0) {
    *cut = true;
    return *kEmpty;
  }
  Decoded decoded;
  WideString text;
  if (const CPDF_Stream* stream = js->AsStream()) {
    if (decode_left_ == 0) {
      *cut = true;
      return *kEmpty;
    }
    text = PDF_DecodeText(StreamBytes(stream, &decoded.cut));
  } else {
    text = js->GetUnicodeText();
  }
  size_t written = 0;
  bool source_cut = false;
  decoded.text = json::CutText(text, kMaxScriptBytes, &written, &source_cut);
  decoded.cut = decoded.cut || source_cut;
  const size_t room = decoded_left_ / sizeof(wchar_t);
  if (decoded.text.GetLength() > room) {
    decoded.text = decoded.text.First(room);
    decoded.cut = true;
    decoded_left_ = 0;
  } else {
    decoded_left_ -= decoded.text.GetLength() * sizeof(wchar_t);
  }
  *cut = *cut || decoded.cut;
  return decoded_.emplace(js, std::move(decoded)).first->second.text;
}

DataVector<uint8_t> ScriptReader::StoredBytes(const CPDF_Stream* stream,
                                              bool* cut) {
  const size_t size = std::min(
      {stream->GetRawSize(), kMaxScriptStreamBytes, decode_left_});
  if (size < stream->GetRawSize()) {
    *cut = true;
  }
  decode_left_ -= size;
  DataVector<uint8_t> bytes(size);
  if (size == 0 || !stream->ReadRawBlock(bytes, 0)) {
    bytes.clear();
  }
  return bytes;
}

DataVector<uint8_t> ScriptReader::StreamBytes(const CPDF_Stream* stream,
                                              bool* cut) {
  const size_t raw_size = stream->GetRawSize();
  if (raw_size == 0) {
    return DataVector<uint8_t>();
  }
  // The stored bytes are what the file holds once PDFium has decrypted them:
  // it decrypts a stream as it parses the object, before any filter.
  std::optional<DecoderArray> decoders =
      stream->HasFilter() ? GetDecoderArray(stream->GetDict())
                          : DecoderArray();
  if (!decoders.has_value() || decoders.value().empty()) {
    // No filter, or a /Filter PDFium cannot use: it reads the stored bytes.
    return StoredBytes(stream, cut);
  }
  if (Growth(decoders.value().front().first) == 0) {
    // PDFium takes the first filter for an image's and decodes nothing: it
    // reads the stored bytes.
    return StoredBytes(stream, cut);
  }
  // A filtered stream is read whole before it is decoded.
  if (raw_size > decode_left_) {
    decode_left_ = 0;
    *cut = true;
    return DataVector<uint8_t>();
  }
  decode_left_ -= raw_size;
  const size_t limit = std::min(kMaxScriptStreamBytes, decode_left_);
  if (limit == 0) {
    *cut = true;
    return DataVector<uint8_t>();
  }
  auto acc = pdfium::MakeRetain<CPDF_StreamAcc>(pdfium::WrapRetain(stream));
  // A plain FlateDecode, alone or after ASCII85Decode and ASCIIHexDecode
  // filters, is decoded here: the ASCII filters by PDFium's decoders, which
  // give at most 4 bytes for each they read, and the inflating with a cap.
  const DecoderArray& chain = decoders.value();
  bool inflated_here =
      IsPlainFlate(chain.back().first, chain.back().second.Get());
  for (size_t i = 0; i + 1 < chain.size() && inflated_here; ++i) {
    inflated_here = IsAsciiFilter(chain[i].first);
  }
  if (inflated_here) {
    acc->LoadAllDataRaw();
    const pdfium::span<const uint8_t> raw = acc->GetSpan();
    pdfium::span<const uint8_t> input = raw;
    DataVector<uint8_t> stage;
    // As PDFium does: a filter that fails leaves the stream its stored bytes.
    bool failed = false;
    for (size_t i = 0; i + 1 < chain.size() && !failed; ++i) {
      // Charged before it is decoded, 4 more for a last group cut short.
      const size_t growth = Growth(chain[i].first);
      if (decode_left_ < 4 || input.size() > (decode_left_ - 4) / growth) {
        decode_left_ = 0;
        *cut = true;
        return DataVector<uint8_t>();
      }
      decode_left_ -= input.size() * growth + 4;
      fxcodec::DataAndBytesConsumed decoded = growth == 1 ? HexDecode(input)
                                                          : A85Decode(input);
      failed = decoded.bytes_consumed == FX_INVALID_OFFSET;
      stage = std::move(decoded.data);
      input = stage;
    }
    const size_t room = std::min(kMaxScriptStreamBytes, decode_left_);
    bool more = false;
    DataVector<uint8_t> bytes;
    if (!failed && room > 0) {
      bytes = InflateFirst(input, room, &more);
    }
    if (bytes.empty()) {
      // As PDFium does: a stream that decodes to nothing keeps its stored
      // bytes, which are charged already.
      pdfium::span<const uint8_t> kept = raw;
      if (kept.size() > limit) {
        kept = kept.first(limit);
        *cut = true;
      }
      return DataVector<uint8_t>(kept.begin(), kept.end());
    }
    *cut = *cut || more;
    decode_left_ -= bytes.size();
    return bytes;
  }
  // PDFium's stream reader runs these filters to the end with no cap, so the
  // stream is decoded only when what every stage of it could produce fits
  // what the allowance has left, and it is charged that before it is
  // decoded. Of what it gives, the first kMaxScriptStreamBytes are kept.
  std::optional<size_t> cost =
      DecodeCost(decoders.value(), raw_size, decode_left_, decode_left_);
  if (!cost.has_value()) {
    *cut = true;
    return DataVector<uint8_t>();
  }
  decode_left_ -= cost.value();
  acc->LoadAllDataFiltered();
  DataVector<uint8_t> bytes = acc->DetachData();
  if (bytes.size() > kMaxScriptStreamBytes) {
    bytes.resize(kMaxScriptStreamBytes);
    bytes.shrink_to_fit();
    *cut = true;
  }
  return bytes;
}

const std::vector<WideString>& ScriptReader::Sources(const CPDF_Object* action,
                                                     bool* cut) {
  if (!action || !Work(1)) {
    if (action) {
      *cut = true;
    }
    return none_;
  }
  RetainPtr<const CPDF_Object> first = action->GetDirect();
  if (!first) {
    return none_;
  }
  auto memo = chains_.find(first.Get());
  if (memo != chains_.end()) {
    *cut = *cut || memo->second.cut;
    return memo->second.sources;
  }
  Chain chain;
  size_t read = 0;
  std::set<const CPDF_Object*> seen;
  // Depth first: an action, then its /Next in order. Pushed last first.
  std::vector<RetainPtr<const CPDF_Object>> stack;
  stack.push_back(first);
  while (!stack.empty()) {
    RetainPtr<const CPDF_Object> object = stack.back()->GetDirect();
    stack.pop_back();
    if (!object || !seen.insert(object.Get()).second) {
      continue;
    }
    if (++read > kMaxChain || !Work(1)) {
      chain.cut = true;
      break;
    }
    if (const CPDF_Array* array = object->AsArray()) {
      if (!Work(array->size())) {
        chain.cut = true;
        break;
      }
      for (size_t i = array->size(); i > 0; --i) {
        RetainPtr<const CPDF_Object> entry = array->GetObjectAt(i - 1);
        if (entry) {
          stack.push_back(std::move(entry));
        }
      }
      continue;
    }
    const CPDF_Dictionary* dict = object->AsDictionary();
    if (!dict) {
      continue;
    }
    if (dict->GetNameFor("S") == "JavaScript") {
      chain.sources.push_back(
          Text(dict->GetDirectObjectFor("JS").Get(), &chain.cut));
    }
    RetainPtr<const CPDF_Object> next = dict->GetObjectFor("Next");
    if (next) {
      stack.push_back(std::move(next));
    }
  }
  *cut = *cut || chain.cut;
  return chains_.emplace(first.Get(), std::move(chain)).first->second.sources;
}

const ScriptReader::Keyed& ScriptReader::KeysWithScripts(
    const CPDF_Dictionary* aa,
    bool* cut) {
  if (!aa || !Work(1)) {
    if (aa) {
      *cut = true;
    }
    return no_keys_;
  }
  auto memo = keyed_.find(aa);
  if (memo != keyed_.end()) {
    return memo->second;
  }
  Keyed keys;
  CPDF_DictionaryLocker locker(aa);
  for (const auto& item : locker) {
    if (!Work(1)) {
      *cut = true;
      break;
    }
    if (!Sources(item.second.Get(), cut).empty()) {
      keys.emplace_back(item.first, item.second);
    }
  }
  return keyed_.emplace(aa, std::move(keys)).first->second;
}

size_t AppendSources(std::string* out,
                     const std::vector<WideString>& sources,
                     Budget* budget,
                     bool* cut) {
  // The brackets.
  if (!budget->Take(2)) {
    *cut = true;
  }
  out->push_back('[');
  size_t count = 0;
  for (const WideString& source : sources) {
    // Quotes and a comma.
    if (!budget->Take(3)) {
      *cut = true;
      break;
    }
    if (count > 0) {
      out->push_back(',');
    }
    AppendWideText(out, source, kMaxScriptBytes, budget, cut);
    ++count;
    if (budget->spent()) {
      break;
    }
  }
  out->push_back(']');
  return count;
}

size_t AppendScripts(std::string* out,
                     ScriptReader* reader,
                     const CPDF_Object* action,
                     bool* cut) {
  return AppendSources(out, reader->Sources(action, cut), reader->budget(),
                       cut);
}

char* Copy(const std::string& text) {
  char* json = static_cast<char*>(malloc(text.size() + 1));
  if (json) {
    memcpy(json, text.c_str(), text.size() + 1);
  }
  return json;
}

namespace {

// Room past compressBound() for a stored stream whose deflate data is laid
// out less tightly than zlib's (more blocks, a preset dictionary's id).
constexpr size_t kDeflateMargin = 64 * 1024;

// All that |raw| inflates to, read to the end of the zlib stream; nullopt
// when it goes bad or ends first, or gives more than |limit| bytes. Never
// holds more than |limit|.
std::optional<DataVector<uint8_t>> InflateWhole(
    pdfium::span<const uint8_t> raw,
    size_t limit) {
  Inflater inflater;
  if (!inflater.started || raw.empty()) {
    return std::nullopt;
  }
  z_stream* z = &inflater.z;
  z->next_in = const_cast<Bytef*>(raw.data());
  z->avail_in = static_cast<uInt>(
      std::min<size_t>(raw.size(), std::numeric_limits<uInt>::max()));
  DataVector<uint8_t> out(
      std::min(limit, std::max<size_t>(raw.size(), 2048) * 2));
  size_t filled = 0;
  while (true) {
    if (filled == out.size()) {
      if (filled == limit) {
        // Full. The stream must end here, with not one byte more.
        uint8_t next = 0;
        z->next_out = &next;
        z->avail_out = 1;
        if (inflate(z, Z_NO_FLUSH) == Z_STREAM_END && z->avail_out == 1) {
          break;
        }
        return std::nullopt;
      }
      out.resize(std::min(limit, out.size() * 2));
    }
    pdfium::span<uint8_t> room = pdfium::span(out).subspan(filled);
    const uInt asked = static_cast<uInt>(
        std::min<size_t>(room.size(), std::numeric_limits<uInt>::max()));
    z->next_out = room.data();
    z->avail_out = asked;
    const int result = inflate(z, Z_NO_FLUSH);
    filled += asked - z->avail_out;
    if (result == Z_STREAM_END) {
      break;
    }
    if (result != Z_OK) {
      // Bad data, or the input ran out before the stream ended.
      return std::nullopt;
    }
  }
  out.resize(filled);
  return out;
}

}  // namespace

std::optional<DataVector<uint8_t>> DecodeWhole(const CPDF_Stream* stream,
                                               size_t limit) {
  // The stored bytes are what the file holds once PDFium has decrypted them.
  if (!stream->HasFilter()) {
    const size_t size = stream->GetRawSize();
    if (size > limit) {
      return std::nullopt;
    }
    DataVector<uint8_t> bytes(size);
    if (size > 0 && !stream->ReadRawBlock(bytes, 0)) {
      return std::nullopt;
    }
    return bytes;
  }
  std::optional<DecoderArray> decoders = GetDecoderArray(stream->GetDict());
  if (!decoders.has_value() || decoders.value().size() != 1) {
    return std::nullopt;
  }
  const ByteString& filter = decoders.value().front().first;
  if (filter != "FlateDecode" && filter != "Fl") {
    return std::nullopt;
  }
  std::optional<fxcodec::DecodeParams> params;
  if (const CPDF_Dictionary* dict =
          ToDictionary(decoders.value().front().second.Get())) {
    params = GetAndCheckDecodeParams(dict);
    if (!params.has_value()) {
      return std::nullopt;
    }
  }
  const fxcodec::PredictorType predictor =
      params.has_value() ? fxcodec::GetPredictor(params.value().predictor)
                         : fxcodec::PredictorType::kNone;
  if (predictor == fxcodec::PredictorType::kTiff) {
    return std::nullopt;
  }
  // Deflate grows data it cannot shrink by at most what compressBound()
  // allows; a stored stream longer than that, with a margin, cannot inflate
  // to |limit| or less, and is not read.
  if (stream->GetRawSize() > compressBound(limit) + kDeflateMargin) {
    return std::nullopt;
  }
  auto acc = pdfium::MakeRetain<CPDF_StreamAcc>(pdfium::WrapRetain(stream));
  acc->LoadAllDataRaw();
  std::optional<DataVector<uint8_t>> inflated =
      InflateWhole(acc->GetSpan(), limit);
  if (!inflated.has_value() || predictor == fxcodec::PredictorType::kNone) {
    return inflated;
  }
  const fxcodec::DecodeParams& p = params.value();
  fxcodec::DataAndBytesConsumed undone = fxcodec::ApplyPredictor(
      std::move(inflated.value()), p.predictor, p.colors, p.bits_per_component,
      p.columns, 0);
  if (undone.bytes_consumed == FX_INVALID_OFFSET) {
    return std::nullopt;
  }
  return std::move(undone.data);
}

std::optional<ByteString> BaseFontFor(const CPDF_Document* doc,
                                      const CPDF_Dictionary* dict,
                                      const ByteString& resource) {
  const auto dictionary = [](const CPDF_Dictionary* in, ByteStringView key) {
    RetainPtr<const CPDF_Object> object =
        in ? in->GetDirectObjectFor(key) : nullptr;
    return ToDictionary(std::move(object));
  };
  const CPDF_Dictionary* root = doc ? doc->GetRoot() : nullptr;
  RetainPtr<const CPDF_Dictionary> acro_form = dictionary(root, "AcroForm");
  for (const CPDF_Dictionary* holder : {dict, acro_form.Get()}) {
    RetainPtr<const CPDF_Dictionary> dr = dictionary(holder, "DR");
    RetainPtr<const CPDF_Dictionary> fonts = dictionary(dr.Get(), "Font");
    RetainPtr<const CPDF_Dictionary> font =
        dictionary(fonts.Get(), resource.AsStringView());
    RetainPtr<const CPDF_Object> base =
        font ? font->GetDirectObjectFor("BaseFont") : nullptr;
    if (base && base->IsName()) {
      return base->GetString();
    }
  }
  return std::nullopt;
}

}  // namespace inkbar::report
