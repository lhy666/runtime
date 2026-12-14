// Copyright 2026 Baidu Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "public/epdf_baidu_range.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <utility>
#include <vector>

#include "build/build_config.h"

#if !defined(__EMSCRIPTEN__) || defined(__EMSCRIPTEN_PTHREADS__)
#define EPDF_BAIDU_HAS_RANGE_COORDINATOR 1
#include <condition_variable>
#include <deque>
#include <mutex>
#include <unordered_map>
#if BUILDFLAG(IS_WIN)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winioctl.h>
#elif BUILDFLAG(IS_POSIX)
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#endif
#else
#define EPDF_BAIDU_HAS_RANGE_COORDINATOR 0
#endif

#include "constants/catalog.h"
#include "core/fpdfapi/page/cpdf_docpagedata.h"
#include "core/fpdfapi/parser/cpdf_array.h"
#include "core/fpdfapi/parser/cpdf_base_document.h"
#include "core/fpdfapi/parser/cpdf_data_avail.h"
#include "core/fpdfapi/parser/cpdf_dictionary.h"
#include "core/fpdfapi/parser/cpdf_document.h"
#include "core/fpdfapi/parser/cpdf_object.h"
#include "core/fpdfapi/parser/cpdf_page_object_avail.h"
#include "core/fpdfapi/parser/cpdf_parser.h"
#include "core/fpdfapi/parser/cpdf_read_validator.h"
#include "core/fpdfapi/parser/cpdf_reference.h"
#include "core/fpdfapi/parser/cpdf_stream.h"
#include "core/fpdfapi/render/cpdf_docrenderdata.h"
#include "core/fxcrt/compiler_specific.h"
#include "core/fxcrt/fx_safe_types.h"
#include "core/fxcrt/fx_stream.h"
#include "core/fxcrt/numerics/safe_conversions.h"
#include "core/fxcrt/retain_ptr.h"
#include "core/fxcrt/unowned_ptr_exclusion.h"
#include "core/fxcrt/widestring.h"
#include "fpdfsdk/cpdfsdk_helpers.h"
#include "fpdfsdk/epdf_baidu_json.h"

namespace {

constexpr size_t kMaxSigFieldWalkNodes = 10000;

void* AllocJsonResult(const std::string& json, unsigned long* out_size) {
  if (out_size) {
    *out_size = static_cast<unsigned long>(json.size());
  }
  void* buf = std::malloc(json.empty() ? 1 : json.size());
  if (!buf) {
    if (out_size) {
      *out_size = 0;
    }
    return nullptr;
  }
  if (!json.empty()) {
    std::memcpy(buf, json.data(), json.size());
  }
  return buf;
}

class ProberFileAvail final : public CPDF_DataAvail::FileAvail {
 public:
  explicit ProberFileAvail(FX_FILEAVAIL* avail) : avail_(avail) {}
  ~ProberFileAvail() override = default;

  bool IsDataAvail(FX_FILESIZE offset, size_t size) override {
    if (!avail_ || !avail_->IsDataAvail) {
      return false;
    }
    return !!avail_->IsDataAvail(avail_, pdfium::checked_cast<size_t>(offset),
                                 size);
  }

 private:
  UNOWNED_PTR_EXCLUSION FX_FILEAVAIL* const avail_;
};

class ProberFileAccess final : public IFX_SeekableReadStream {
 public:
  CONSTRUCT_VIA_MAKE_RETAIN;

  FX_FILESIZE GetSize() override { return file_ ? file_->m_FileLen : 0; }

  bool ReadBlockAtOffset(pdfium::span<uint8_t> buffer,
                         FX_FILESIZE offset) override {
    if (!file_ || !file_->m_GetBlock || buffer.empty() || offset < 0) {
      return false;
    }
    if (!pdfium::IsValueInRangeForNumericType<FX_FILESIZE>(buffer.size())) {
      return false;
    }
    FX_SAFE_FILESIZE new_pos = buffer.size();
    new_pos += offset;
    return new_pos.IsValid() && new_pos.ValueOrDie() <= GetSize() &&
           file_->m_GetBlock(
               file_->m_Param, pdfium::checked_cast<unsigned long>(offset),
               buffer.data(),
               pdfium::checked_cast<unsigned long>(buffer.size()));
  }

 private:
  explicit ProberFileAccess(FPDF_FILEACCESS* file) : file_(file) {}
  ~ProberFileAccess() override = default;

  UNOWNED_PTR_EXCLUSION FPDF_FILEACCESS* const file_;
};

struct ByteRangeSegment {
  uint64_t offset = 0;
  uint64_t length = 0;
};

class ProberDownloadHints final : public CPDF_DataAvail::DownloadHints {
 public:
  ProberDownloadHints() = default;
  ~ProberDownloadHints() override = default;

  void Clear() { ranges_.clear(); }
  size_t Count() const { return ranges_.size(); }

  void AddSegment(FX_FILESIZE offset, size_t size) override {
    if (offset < 0 || size == 0) {
      return;
    }
    ranges_.push_back(
        {static_cast<uint64_t>(offset), static_cast<uint64_t>(size)});
  }

  std::vector<ByteRangeSegment> MergedRanges() const {
    if (ranges_.empty()) {
      return {};
    }
    std::vector<ByteRangeSegment> sorted = ranges_;
    std::sort(sorted.begin(), sorted.end(),
              [](const ByteRangeSegment& a, const ByteRangeSegment& b) {
                if (a.offset != b.offset) {
                  return a.offset < b.offset;
                }
                return a.length < b.length;
              });
    std::vector<ByteRangeSegment> merged;
    merged.push_back(sorted[0]);
    for (size_t i = 1; i < sorted.size(); ++i) {
      ByteRangeSegment& back = merged.back();
      const uint64_t back_end = back.offset + back.length;
      const uint64_t cur_end = sorted[i].offset + sorted[i].length;
      if (sorted[i].offset <= back_end) {
        if (cur_end > back_end) {
          back.length = cur_end - back.offset;
        }
      } else {
        merged.push_back(sorted[i]);
      }
    }
    return merged;
  }

 private:
  std::vector<ByteRangeSegment> ranges_;
};

struct RangeProberState {
  ~RangeProberState() {
    first_page_avail.reset();
    doc.reset();
    data_avail.reset();
  }

  std::unique_ptr<CPDF_DataAvail::FileAvail> file_avail;
  RetainPtr<IFX_SeekableReadStream> file_read;
  std::unique_ptr<CPDF_DataAvail> data_avail;
  std::unique_ptr<CPDF_Document> doc;
  std::unique_ptr<CPDF_PageObjectAvail> first_page_avail;
  ProberDownloadHints hints;
  ByteString password;
  bool doc_error = false;
  bool data_avail_doc = false;
  bool page_tree_warmed = false;
  int linearized_status = PDF_LINEARIZATION_UNKNOWN;
  int page_count = 0;

  void BindHints() {
    if (data_avail && data_avail->GetValidator()) {
      data_avail->GetValidator()->SetDownloadHints(&hints);
    }
    if (doc && doc->GetParser() && doc->GetParser()->GetReadValidator()) {
      doc->GetParser()->GetReadValidator()->SetDownloadHints(&hints);
    }
  }

  void UnbindHints() {
    if (data_avail && data_avail->GetValidator()) {
      data_avail->GetValidator()->SetDownloadHints(nullptr);
    }
    if (doc && doc->GetParser() && doc->GetParser()->GetReadValidator()) {
      doc->GetParser()->GetReadValidator()->SetDownloadHints(nullptr);
    }
  }

  void ResetValidatorErrors() {
    if (data_avail && data_avail->GetValidator()) {
      data_avail->GetValidator()->ResetErrors();
    }
    if (doc && doc->GetParser() && doc->GetParser()->GetReadValidator()) {
      doc->GetParser()->GetReadValidator()->ResetErrors();
    }
  }
};

std::string SerializeProberResult(const char* status,
                                  int linearized,
                                  int page_count,
                                  const std::vector<ByteRangeSegment>& ranges) {
  std::ostringstream os;
  os << "{\"status\":";
  epdf_baidu::AppendJsonString(os, status);
  os << ",\"linearized\":" << linearized << ",\"pageCount\":" << page_count
     << ",\"ranges\":[";
  for (size_t i = 0; i < ranges.size(); ++i) {
    if (i > 0) {
      os << ',';
    }
    os << "{\"offset\":" << ranges[i].offset
       << ",\"length\":" << ranges[i].length << "}";
  }
  os << "]}";
  return os.str();
}

void TouchDictObjectForHints(const CPDF_Dictionary* dict, const char* key) {
  if (!dict) {
    return;
  }
  RetainPtr<const CPDF_Object> obj = dict->GetObjectFor(key);
  if (obj) {
    (void)obj->GetDirect();
  }
}

void TouchPageGeometryAndActionHints(RangeProberState* state,
                                       const CPDF_Dictionary* page_dict,
                                       bool all_boxes) {
  if (!page_dict) {
    return;
  }
  TouchDictObjectForHints(page_dict, "MediaBox");
  TouchDictObjectForHints(page_dict, "CropBox");
  if (all_boxes) {
    TouchDictObjectForHints(page_dict, "BleedBox");
    TouchDictObjectForHints(page_dict, "TrimBox");
    TouchDictObjectForHints(page_dict, "ArtBox");
  }
  TouchDictObjectForHints(page_dict, "VP");
  RetainPtr<const CPDF_Dictionary> aa = page_dict->GetDictFor("AA");
  if (aa) {
    TouchDictObjectForHints(aa.Get(), "O");
    TouchDictObjectForHints(aa.Get(), "C");
  }
  state->ResetValidatorErrors();
}

// Read-only recursive walk of /Pages -> /Kids collecting chunk hints for page
// tree nodes and leaf /Page dicts without pulling page /Contents or resources.
void WalkPageTreeForHints(RangeProberState* state,
                          const CPDF_Dictionary* node,
                          std::set<const CPDF_Dictionary*>* visited,
                          unsigned long max_fruitless_pages,
                          unsigned long* fruitless,
                          bool* hit_fruitless_limit,
                          bool include_annots,
                          bool shallow_leaves,
                          const std::set<int>* target_page_filter,
                          int* current_page_index) {
  if (!node || !visited->insert(node).second) {
    return;
  }
  if (max_fruitless_pages > 0 && *fruitless >= max_fruitless_pages) {
    *hit_fruitless_limit = true;
    return;
  }
  RetainPtr<const CPDF_Array> kids = node->GetArrayFor("Kids");
  state->ResetValidatorErrors();
  if (!kids) {
    // Leaf /Page dictionary.
    const int page_idx = (*current_page_index)++;
    *fruitless = 0;
    if (!include_annots && !shallow_leaves) {
      TouchPageGeometryAndActionHints(state, node, /*all_boxes=*/true);
    }
    if (include_annots &&
        (!target_page_filter || target_page_filter->count(page_idx) > 0)) {
      RetainPtr<const CPDF_Array> annots = node->GetArrayFor("Annots");
      state->ResetValidatorErrors();
      if (annots) {
        const size_t annot_count = annots->size();
        for (size_t j = 0; j < annot_count; ++j) {
          RetainPtr<const CPDF_Dictionary> annot = annots->GetDictAt(j);
          if (annot) {
            TouchDictObjectForHints(annot.Get(), "AP");
            TouchDictObjectForHints(annot.Get(), "Parent");
            TouchDictObjectForHints(annot.Get(), "V");
          }
          state->ResetValidatorErrors();
        }
      }
    }
    return;
  }

  TouchDictObjectForHints(node, "MediaBox");
  TouchDictObjectForHints(node, "CropBox");
  state->ResetValidatorErrors();

  const int count = node->GetIntegerFor("Count");
  if (shallow_leaves && count > 1 &&
      static_cast<int>(kids->size()) == count) {
    bool all_refs = true;
    for (size_t i = 0; i < kids->size(); ++i) {
      RetainPtr<const CPDF_Object> item = kids->GetObjectAt(i);
      if (!item || !item->IsReference()) {
        all_refs = false;
        break;
      }
    }
    if (all_refs) {
      if (*current_page_index == 0) {
        RetainPtr<const CPDF_Dictionary> page0 = kids->GetDictAt(0);
        state->ResetValidatorErrors();
        if (page0) {
          TouchPageGeometryAndActionHints(state, page0.Get(),
                                          /*all_boxes=*/false);
        }
      }
      *fruitless = 0;
      *current_page_index += count;
      return;
    }
  }

  for (size_t i = 0; i < kids->size(); ++i) {
    if (max_fruitless_pages > 0 && *fruitless >= max_fruitless_pages) {
      *hit_fruitless_limit = true;
      return;
    }
    const size_t hints_before = state->hints.Count();
    state->ResetValidatorErrors();
    RetainPtr<const CPDF_Dictionary> kid = kids->GetDictAt(i);
    if (!kid) {
      state->ResetValidatorErrors();
      if (state->hints.Count() > hints_before) {
        *fruitless = 0;
      } else {
        ++(*fruitless);
      }
      // Best-effort advance of page counter only if /Kids element was a leaf;
      // cannot know /Count for unloaded intermediate /Pages, which is fine for filter.
      ++(*current_page_index);
      continue;
    }
    WalkPageTreeForHints(state, kid.Get(), visited, max_fruitless_pages,
                         fruitless, hit_fruitless_limit, include_annots,
                         shallow_leaves, target_page_filter,
                         current_page_index);
  }
}

void WarmDocumentPagesForHints(RangeProberState* state,
                               const int* target_pages,
                               unsigned long target_page_count,
                               unsigned long max_fruitless_pages,
                               bool include_annots,
                               bool shallow_leaves) {
  if (!state || !state->doc) {
    return;
  }
  CPDF_Document* doc = state->doc.get();
  const int page_count = doc->GetPageCount();
  state->page_count = page_count;

  if (include_annots && doc->GetRoot()) {
    TouchDictObjectForHints(doc->GetRoot(), pdfium::catalog::kAcroForm);
    TouchDictObjectForHints(doc->GetRoot(), "Perms");
    state->ResetValidatorErrors();
  }

  // If explicit target pages are given, probe only those via GetPageDictionary.
  std::set<int> target_filter;
  if (target_pages && target_page_count > 0) {
    for (unsigned long i = 0; i < target_page_count; ++i) {
      if (target_pages[i] >= 0 && target_pages[i] < page_count) {
        target_filter.insert(target_pages[i]);
      }
    }
    for (int page_index : target_filter) {
      state->ResetValidatorErrors();
      RetainPtr<const CPDF_Dictionary> pd = doc->GetPageDictionary(page_index);
      state->ResetValidatorErrors();
      if (pd && !include_annots && !shallow_leaves) {
        TouchPageGeometryAndActionHints(state, pd.Get(), /*all_boxes=*/true);
      }
      if (pd && include_annots) {
        RetainPtr<const CPDF_Array> annots = pd->GetArrayFor("Annots");
        state->ResetValidatorErrors();
        if (annots) {
          for (size_t j = 0; j < annots->size(); ++j) {
            RetainPtr<const CPDF_Dictionary> annot = annots->GetDictAt(j);
            if (annot) {
              TouchDictObjectForHints(annot.Get(), "AP");
              TouchDictObjectForHints(annot.Get(), "Parent");
              TouchDictObjectForHints(annot.Get(), "V");
            }
            state->ResetValidatorErrors();
          }
        }
      }
    }
    return;
  }

  const CPDF_Dictionary* root = doc->GetRoot();
  const CPDF_Dictionary* pages_dict =
      root ? root->GetDictFor(pdfium::catalog::kPages).Get() : nullptr;
  state->ResetValidatorErrors();
  if (!pages_dict) {
    return;
  }

  std::set<const CPDF_Dictionary*> visited;
  unsigned long fruitless = 0;
  bool hit_limit = false;
  int current_page_index = 0;
  WalkPageTreeForHints(state, pages_dict, &visited, max_fruitless_pages,
                       &fruitless, &hit_limit, include_annots, shallow_leaves,
                       nullptr, &current_page_index);
  if (!hit_limit && state->hints.Count() == 0) {
    state->page_tree_warmed = true;
  }
}

// Shallowly warm Catalog /PageLabels, /Names (/Dests, /Pages), /Perms,
// /AcroForm /Fields, and field /Kids (+ /Lock) without dereferencing
// signature /V streams or /AP appearance streams.
void WarmCatalogFieldsForOpenHints(RangeProberState* state) {
  if (!state || !state->doc) {
    return;
  }
  const CPDF_Dictionary* root = state->doc->GetRoot();
  state->ResetValidatorErrors();
  if (!root) {
    return;
  }
  RetainPtr<const CPDF_Dictionary> page_labels = root->GetDictFor("PageLabels");
  state->ResetValidatorErrors();
  if (page_labels) {
    TouchDictObjectForHints(page_labels.Get(), "Nums");
    state->ResetValidatorErrors();
  }

  RetainPtr<const CPDF_Dictionary> names = root->GetDictFor("Names");
  state->ResetValidatorErrors();
  if (names) {
    TouchDictObjectForHints(names.Get(), "Dests");
    state->ResetValidatorErrors();
    TouchDictObjectForHints(names.Get(), "Pages");
    state->ResetValidatorErrors();
  }

  (void)root->GetDictFor("Perms");
  state->ResetValidatorErrors();

  RetainPtr<const CPDF_Dictionary> acro_form =
      root->GetDictFor(pdfium::catalog::kAcroForm);
  state->ResetValidatorErrors();
  if (!acro_form) {
    return;
  }

  RetainPtr<const CPDF_Array> fields = acro_form->GetArrayFor("Fields");
  state->ResetValidatorErrors();
  if (!fields) {
    return;
  }

  std::vector<RetainPtr<const CPDF_Dictionary>> stack;
  std::set<const CPDF_Dictionary*> visited;
  for (size_t i = fields->size(); i > 0; --i) {
    RetainPtr<const CPDF_Dictionary> field_dict = fields->GetDictAt(i - 1);
    state->ResetValidatorErrors();
    if (field_dict) {
      stack.push_back(std::move(field_dict));
    }
  }

  size_t walked = 0;
  while (!stack.empty() && walked < kMaxSigFieldWalkNodes) {
    RetainPtr<const CPDF_Dictionary> dict = std::move(stack.back());
    stack.pop_back();
    if (!dict || !visited.insert(dict.Get()).second) {
      continue;
    }
    ++walked;

    (void)dict->GetDictFor("Lock");
    state->ResetValidatorErrors();

    RetainPtr<const CPDF_Array> kids = dict->GetArrayFor("Kids");
    state->ResetValidatorErrors();
    if (kids && !kids->IsEmpty()) {
      for (size_t k = kids->size(); k > 0; --k) {
        RetainPtr<const CPDF_Dictionary> kd = kids->GetDictAt(k - 1);
        state->ResetValidatorErrors();
        if (kd) {
          stack.push_back(std::move(kd));
        }
      }
    }
  }
}

ByteString ReadPdfStringUtf8(const CPDF_Dictionary* dict, const char* key) {
  if (!dict) {
    return ByteString();
  }
  RetainPtr<const CPDF_Object> obj = dict->GetDirectObjectFor(key);
  if (!obj || (!obj->IsString() && !obj->IsName())) {
    return ByteString();
  }
  return obj->GetUnicodeText().ToUTF8();
}

ByteString ReadPdfNameUtf8(const CPDF_Dictionary* dict, const char* key) {
  if (!dict) {
    return ByteString();
  }
  RetainPtr<const CPDF_Object> obj = dict->GetDirectObjectFor(key);
  if (!obj || !obj->IsName()) {
    return ByteString();
  }
  return obj->GetString();
}

std::optional<int> ResolvePageIndexByDict(
    CPDF_Document* doc,
    const std::map<uint32_t, int>& page_objnum_to_index,
    const CPDF_Dictionary* widget_dict) {
  if (!doc || !widget_dict) {
    return std::nullopt;
  }
  RetainPtr<const CPDF_Dictionary> p_dict = widget_dict->GetDictFor("P");
  if (p_dict && p_dict->GetObjNum()) {
    auto it = page_objnum_to_index.find(p_dict->GetObjNum());
    if (it != page_objnum_to_index.end()) {
      return it->second;
    }
  }
  const uint32_t widget_objnum = widget_dict->GetObjNum();
  if (!widget_objnum) {
    return std::nullopt;
  }
  const int page_count = doc->GetPageCount();
  for (int i = 0; i < page_count; ++i) {
    RetainPtr<const CPDF_Dictionary> page_dict = doc->GetPageDictionary(i);
    if (!page_dict) {
      continue;
    }
    RetainPtr<const CPDF_Array> annots = page_dict->GetArrayFor("Annots");
    if (!annots) {
      continue;
    }
    for (size_t k = 0; k < annots->size(); ++k) {
      RetainPtr<const CPDF_Dictionary> annot = annots->GetDictAt(k);
      if (annot && annot->GetObjNum() == widget_objnum) {
        return i;
      }
    }
  }
  return std::nullopt;
}

struct UnsignedWidgetInfo {
  uint32_t field_objnum = 0;
  ByteString field_name;
  int field_flags = 0;
  bool has_widget = false;
  uint32_t widget_objnum = 0;
  int page_index = -1;
  float left = 0.0f;
  float bottom = 0.0f;
  float right = 0.0f;
  float top = 0.0f;
  ByteString lock_action;
  int lock_permission = 0;
  std::vector<ByteString> lock_fields;
};

struct SigProbeFrame {
  RetainPtr<const CPDF_Dictionary> dict;
  ByteString prefix;
  ByteString inherited_ft;
  int inherited_ff = 0;
  bool inherited_has_v = false;
  RetainPtr<const CPDF_Dictionary> inherited_lock;
};

ByteString NormalizeLockActionName(ByteStringView raw) {
  if (raw == "All") {
    return "all";
  }
  if (raw == "Include") {
    return "include";
  }
  if (raw == "Exclude") {
    return "exclude";
  }
  return ByteString();
}

}  // namespace

FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_DocumentResetReadErrors(FPDF_DOCUMENT document) {
  CPDF_Document* doc = CPDFDocumentFromFPDFDocument(document);
  if (!doc || !doc->GetParser()) {
    return 0;
  }
  RetainPtr<CPDF_ReadValidator> validator =
      doc->GetParser()->GetReadValidator();
  if (!validator) {
    return 0;
  }
  validator->ResetErrors();
  return 1;
}

FPDF_EXPORT void* FPDF_CALLCONV
EPDFBaidu_RangeProberCreate(FX_FILEAVAIL* file_avail,
                            FPDF_FILEACCESS* file_access,
                            FPDF_BYTESTRING password) {
  if (!file_avail || !file_access) {
    return nullptr;
  }
  auto state = std::make_unique<RangeProberState>();
  state->file_avail = std::make_unique<ProberFileAvail>(file_avail);
  state->file_read = pdfium::MakeRetain<ProberFileAccess>(file_access);
  state->data_avail = std::make_unique<CPDF_DataAvail>(state->file_avail.get(),
                                                       state->file_read);
  state->password = password ? ByteString(password) : ByteString();
  return state.release();
}

FPDF_EXPORT void* FPDF_CALLCONV
EPDFBaidu_RangeProberAdvanceToOwnedBuffer(void* prober,
                                          int mode,
                                          const int* target_pages,
                                          unsigned long target_page_count,
                                          unsigned long max_fruitless_pages,
                                          unsigned long* out_size) {
  if (out_size) {
    *out_size = 0;
  }
  auto* state = static_cast<RangeProberState*>(prober);
  if (!state || !state->data_avail) {
    return AllocJsonResult(SerializeProberResult("error", -1, 0, {}), out_size);
  }
  if (state->doc_error) {
    return AllocJsonResult(
        SerializeProberResult("error", state->linearized_status,
                              state->page_count, {}),
        out_size);
  }

  state->hints.Clear();
  state->ResetValidatorErrors();
  state->BindHints();

  const char* status = "ready";
  if (!state->doc) {
    CPDF_DataAvail::DocAvailStatus doc_avail =
        state->data_avail->IsDocAvail(&state->hints);
    // IsDocAvail's HintsScope resets validator hints to nullptr on exit.
    state->BindHints();
    state->linearized_status = state->data_avail->IsLinearizedPDF();

    if (doc_avail == CPDF_DataAvail::kDataError) {
      state->doc_error = true;
      status = "error";
    } else if (doc_avail == CPDF_DataAvail::kDataAvailable) {
      state->ResetValidatorErrors();
      state->BindHints();
      auto [parse_err, parsed_doc] = state->data_avail->ParseDocument(
          std::make_unique<CPDF_DocRenderData>(),
          std::make_unique<CPDF_DocPageData>(), state->password);
      state->BindHints();
      if (parse_err == CPDF_Parser::SUCCESS && parsed_doc) {
        state->doc = std::move(parsed_doc);
        state->data_avail_doc = true;
      } else if (parse_err == CPDF_Parser::PASSWORD_ERROR ||
                 parse_err == CPDF_Parser::HANDLER_ERROR) {
        if (state->hints.Count() == 0) {
          state->doc_error = true;
          status = "error";
        }
      }
    } else if (state->hints.Count() == 0 &&
               state->linearized_status != PDF_LINEARIZED) {
      // PDFium's CPDF_CrossRefAvail rejects non-linearized /Encrypt trailers
      // before LoadAllFile; probe-parse directly with BindHints() so missing
      // trailer/Encrypt ranges are collected and password errors are reported.
      RetainPtr<CPDF_ReadValidator> validator =
          state->data_avail->GetValidator();
      if (validator) {
        auto candidate = std::make_unique<CPDF_Document>(
            std::make_unique<CPDF_DocRenderData>(),
            std::make_unique<CPDF_DocPageData>());
        bool had_read_problems = false;
        CPDF_Parser::Error parse_err = CPDF_Parser::HANDLER_ERROR;
        {
          CPDF_ReadValidator::ScopedSession read_session(validator);
          state->BindHints();
          parse_err = candidate->LoadLinearizedDoc(validator, state->password);
          had_read_problems = validator->has_read_problems();
        }
        state->BindHints();
        if (!had_read_problems && parse_err == CPDF_Parser::SUCCESS) {
          state->doc = std::move(candidate);
        } else if (parse_err == CPDF_Parser::PASSWORD_ERROR ||
                   parse_err == CPDF_Parser::HANDLER_ERROR) {
          if (state->hints.Count() == 0) {
            state->doc_error = true;
            status = "error";
          }
        }
      }
    }
  }

  if (state->doc && !state->doc_error) {
    state->BindHints();
    state->page_count = state->doc->GetPageCount();
    if (mode == EPDF_BAIDU_RANGE_MODE_OPEN) {
      state->ResetValidatorErrors();
      if (state->linearized_status == PDF_LINEARIZED && state->data_avail_doc) {
        const int first_page =
            state->doc->GetParser()
                ? static_cast<int>(state->doc->GetParser()->GetFirstPageNo())
                : 0;
        (void)state->data_avail->IsPageAvail(first_page, &state->hints);
        state->BindHints();
      }
      WarmDocumentPagesForHints(state, target_pages, target_page_count,
                                max_fruitless_pages,
                                /*include_annots=*/false,
                                /*shallow_leaves=*/true);
      WarmCatalogFieldsForOpenHints(state);
      // Fetch page 0's contents/resources incrementally without CheckAcroForm.
      if (state->page_count > 0 &&
          state->linearized_status != PDF_LINEARIZED) {
        if (!state->first_page_avail && state->data_avail->GetValidator()) {
          RetainPtr<const CPDF_Dictionary> page0 =
              state->doc->GetPageDictionary(0);
          state->ResetValidatorErrors();
          if (page0) {
            state->first_page_avail =
                std::make_unique<CPDF_PageObjectAvail>(
                    state->data_avail->GetValidator(), state->doc.get(),
                    std::move(page0));
          }
        }
        if (state->first_page_avail) {
          state->ResetValidatorErrors();
          (void)state->first_page_avail->CheckAvail();
          state->ResetValidatorErrors();
        }
      }
    } else if (mode == EPDF_BAIDU_RANGE_MODE_PAGES) {
      if (state->data_avail_doc && target_pages && target_page_count > 0) {
        for (unsigned long i = 0; i < target_page_count; ++i) {
          state->ResetValidatorErrors();
          (void)state->data_avail->IsPageAvail(target_pages[i], &state->hints);
          state->BindHints();
        }
      }
      WarmDocumentPagesForHints(state, target_pages, target_page_count,
                                max_fruitless_pages,
                                /*include_annots=*/false,
                                /*shallow_leaves=*/false);
      WarmCatalogFieldsForOpenHints(state);
    } else if (mode == EPDF_BAIDU_RANGE_MODE_ANNOTATIONS) {
      if (state->data_avail_doc) {
        state->ResetValidatorErrors();
        (void)state->data_avail->IsFormAvail(&state->hints);
        state->BindHints();
      }
      WarmDocumentPagesForHints(state, target_pages, target_page_count,
                                max_fruitless_pages,
                                /*include_annots=*/true,
                                /*shallow_leaves=*/false);
    }
  }
  if (!state->doc_error &&
      (!state->doc || state->hints.Count() > 0)) {
    status = "need_ranges";
  }

  state->ResetValidatorErrors();
  state->UnbindHints();
  return AllocJsonResult(
      SerializeProberResult(status, state->linearized_status, state->page_count,
                            state->hints.MergedRanges()),
      out_size);
}

FPDF_EXPORT void FPDF_CALLCONV EPDFBaidu_RangeProberDestroy(void* prober) {
  std::unique_ptr<RangeProberState>(static_cast<RangeProberState*>(prober));
}

FPDF_EXPORT void* FPDF_CALLCONV
EPDFBaidu_ProbeSignatureFieldsShallowToOwnedBuffer(
    FPDF_DOCUMENT document,
    FPDF_BOOL include_unsigned_widgets,
    unsigned long* out_size) {
  if (out_size) {
    *out_size = 0;
  }
  CPDF_Document* doc = CPDFDocumentFromFPDFDocument(document);
  if (!doc) {
    return AllocJsonResult(
        "{\"complete\":false,\"hasPerms\":false,\"hasAnySignatureField\":true,"
        "\"hasSignedSignature\":false,\"hasSeedValue\":false,\"sigFlags\":0,"
        "\"unsignedSignatures\":[]}",
        out_size);
  }

  RetainPtr<CPDF_ReadValidator> validator =
      doc->GetParser() ? doc->GetParser()->GetReadValidator() : nullptr;
  std::optional<CPDF_ReadValidator::ScopedSession> read_session;
  if (validator) {
    read_session.emplace(validator);
  }

  bool incomplete = false;
  auto check_and_reset = [&]() {
    if (validator && validator->has_read_problems()) {
      incomplete = true;
      validator->ResetErrors();
    }
  };

  const CPDF_Dictionary* root = doc->GetRoot();
  check_and_reset();
  if (!root) {
    return AllocJsonResult(
        "{\"complete\":false,\"hasPerms\":false,\"hasAnySignatureField\":false,"
        "\"hasSignedSignature\":false,\"hasSeedValue\":false,\"sigFlags\":0,"
        "\"unsignedSignatures\":[]}",
        out_size);
  }

  bool has_perms = false;
  RetainPtr<const CPDF_Dictionary> perms = root->GetDictFor("Perms");
  check_and_reset();
  if (perms) {
    if (perms->KeyExist("DocMDP") || perms->KeyExist("UR3") ||
        perms->KeyExist("UR")) {
      has_perms = true;
    }
  }

  RetainPtr<const CPDF_Dictionary> acro_form =
      root->GetDictFor(pdfium::catalog::kAcroForm);
  check_and_reset();
  const int sig_flags =
      acro_form ? acro_form->GetIntegerFor("SigFlags") : 0;

  if (has_perms) {
    return AllocJsonResult(
        "{\"complete\":true,\"hasPerms\":true,\"hasAnySignatureField\":true,"
        "\"hasSignedSignature\":true,\"hasSeedValue\":false,\"sigFlags\":" +
            std::to_string(sig_flags) + ",\"unsignedSignatures\":[]}",
        out_size);
  }

  bool has_any_sig = false;
  bool has_signed = false;
  bool has_seed_value = false;
  std::vector<UnsignedWidgetInfo> unsigned_nodes;

  RetainPtr<const CPDF_Array> fields =
      acro_form ? acro_form->GetArrayFor("Fields") : nullptr;
  check_and_reset();

  if (fields && !incomplete) {
    std::map<uint32_t, int> page_objnum_to_index;
    if (include_unsigned_widgets) {
      const int page_count = doc->GetPageCount();
      for (int p = 0; p < page_count; ++p) {
        RetainPtr<const CPDF_Dictionary> pd = doc->GetPageDictionary(p);
        check_and_reset();
        if (incomplete) {
          break;
        }
        if (pd && pd->GetObjNum()) {
          page_objnum_to_index[pd->GetObjNum()] = p;
        }
      }
    }

    std::vector<SigProbeFrame> stack;
    std::set<const CPDF_Dictionary*> visited;
    for (size_t i = fields->size(); i > 0 && !incomplete; --i) {
      RetainPtr<const CPDF_Dictionary> field_dict = fields->GetDictAt(i - 1);
      check_and_reset();
      if (incomplete) {
        break;
      }
      if (field_dict) {
        stack.push_back(SigProbeFrame{std::move(field_dict), ByteString(),
                                      ByteString(), 0, false, nullptr});
      }
    }

    auto record_unsigned = [&](const CPDF_Dictionary* dict,
                               const RetainPtr<const CPDF_Array>& kids,
                               const ByteString& full_name,
                               int ff,
                               const RetainPtr<const CPDF_Dictionary>& lock_dict) {
      has_any_sig = true;
      RetainPtr<const CPDF_Object> sv = dict->GetObjectFor("SV");
      check_and_reset();
      if (sv && !sv->IsNull()) {
        has_seed_value = true;
      }
      if (!include_unsigned_widgets || !dict->GetObjNum()) {
        return;
      }
      std::vector<const CPDF_Dictionary*> widget_dicts;
      if (ReadPdfNameUtf8(dict, "Subtype") == "Widget") {
        widget_dicts.push_back(dict);
      } else if (kids && !kids->IsEmpty()) {
        for (size_t k = 0; k < kids->size(); ++k) {
          RetainPtr<const CPDF_Dictionary> kd = kids->GetDictAt(k);
          check_and_reset();
          if (kd && ReadPdfNameUtf8(kd.Get(), "Subtype") == "Widget") {
            widget_dicts.push_back(kd.Get());
          }
        }
      }
      UnsignedWidgetInfo info;
      info.field_objnum = dict->GetObjNum();
      info.field_name = full_name;
      info.field_flags = ff;
      if (!widget_dicts.empty()) {
        const CPDF_Dictionary* widget = widget_dicts[0];
        info.has_widget = true;
        info.widget_objnum =
            widget->GetObjNum() ? widget->GetObjNum() : dict->GetObjNum();
        auto page_idx =
            ResolvePageIndexByDict(doc, page_objnum_to_index, widget);
        check_and_reset();
        info.page_index = page_idx ? *page_idx : -1;
        const CFX_FloatRect rect = widget->GetRectFor("Rect");
        info.left = rect.left;
        info.bottom = rect.bottom;
        info.right = rect.right;
        info.top = rect.top;
      }
      if (lock_dict) {
        info.lock_action =
            NormalizeLockActionName(ReadPdfNameUtf8(lock_dict.Get(), "Action").AsStringView());
        if (!info.lock_action.IsEmpty()) {
          const int perm = lock_dict->GetIntegerFor("P");
          if (perm == 1 || perm == 2 || perm == 3) {
            info.lock_permission = perm;
          }
          if (info.lock_action != "all") {
            RetainPtr<const CPDF_Array> lf = lock_dict->GetArrayFor("Fields");
            check_and_reset();
            if (lf) {
              for (size_t f_i = 0; f_i < lf->size(); ++f_i) {
                RetainPtr<const CPDF_Object> item = lf->GetDirectObjectAt(f_i);
                check_and_reset();
                if (item && item->IsString()) {
                  info.lock_fields.push_back(item->GetUnicodeText().ToUTF8());
                }
              }
            }
          }
        }
      }
      unsigned_nodes.push_back(std::move(info));
    };

    size_t walked = 0;
    while (!stack.empty() && walked < kMaxSigFieldWalkNodes && !has_signed &&
           !incomplete) {
      SigProbeFrame frame = std::move(stack.back());
      stack.pop_back();
      const CPDF_Dictionary* dict = frame.dict.Get();
      if (!dict || !visited.insert(dict).second) {
        continue;
      }
      ++walked;

      ByteString local_name = ReadPdfStringUtf8(dict, "T");
      ByteString full_name = frame.prefix;
      if (!local_name.IsEmpty()) {
        full_name = full_name.IsEmpty()
                        ? local_name
                        : (full_name + "." + local_name);
      }

      ByteString ft = ReadPdfNameUtf8(dict, "FT");
      if (ft.IsEmpty()) {
        ft = frame.inherited_ft;
      }

      const int ff = dict->KeyExist("Ff") ? dict->GetIntegerFor("Ff")
                                          : frame.inherited_ff;
      RetainPtr<const CPDF_Dictionary> lock_dict = dict->GetDictFor("Lock");
      check_and_reset();
      if (incomplete) {
        break;
      }
      if (!lock_dict) {
        lock_dict = frame.inherited_lock;
      }

      // Inspect /V presence without resolving indirect /V dictionary so
      // signatures whose /V sits in an unfetched Range still report signed.
      RetainPtr<const CPDF_Object> v_obj = dict->GetObjectFor("V");
      const bool has_own_v = v_obj && !v_obj->IsNull();
      const bool has_v = frame.inherited_has_v || has_own_v;

      RetainPtr<const CPDF_Array> kids = dict->GetArrayFor("Kids");
      check_and_reset();
      if (incomplete && !(ft == "Sig" && has_v)) {
        break;
      }

      const bool is_widget = ReadPdfNameUtf8(dict, "Subtype") == "Widget";
      if (ft == "Sig") {
        if (has_v) {
          has_any_sig = true;
          has_signed = true;
          break;
        }
        if (!kids || kids->IsEmpty() || is_widget) {
          record_unsigned(dict, kids, full_name, ff, lock_dict);
          continue;
        }
      }

      if (kids && !kids->IsEmpty()) {
        bool has_child_field = false;
        for (size_t k = 0; k < kids->size(); ++k) {
          RetainPtr<const CPDF_Dictionary> kd = kids->GetDictAt(k);
          check_and_reset();
          if (incomplete) {
            break;
          }
          if (kd && (kd->KeyExist("T") || kd->KeyExist("FT") ||
                     kd->KeyExist("Kids") || kd->KeyExist("V"))) {
            has_child_field = true;
          }
        }
        if (incomplete) {
          break;
        }
        if (!has_child_field && ft == "Sig") {
          record_unsigned(dict, kids, full_name, ff, lock_dict);
          continue;
        }
        for (size_t k = kids->size(); k > 0; --k) {
          RetainPtr<const CPDF_Dictionary> kd = kids->GetDictAt(k - 1);
          check_and_reset();
          if (incomplete) {
            break;
          }
          if (kd) {
            stack.push_back(SigProbeFrame{std::move(kd), full_name, ft, ff,
                                          has_v, lock_dict});
          }
        }
      }
    }
    if (walked >= kMaxSigFieldWalkNodes && !stack.empty()) {
      incomplete = true;
    }
  }

  std::ostringstream os;
  os << "{\"complete\":" << (incomplete ? "false" : "true")
     << ",\"hasPerms\":false,\"hasAnySignatureField\":"
     << (has_any_sig ? "true" : "false")
     << ",\"hasSignedSignature\":" << (has_signed ? "true" : "false")
     << ",\"hasSeedValue\":" << (has_seed_value ? "true" : "false")
     << ",\"sigFlags\":" << sig_flags << ",\"unsignedSignatures\":[";
  if (!has_signed && !has_seed_value && include_unsigned_widgets) {
    for (size_t i = 0; i < unsigned_nodes.size(); ++i) {
      if (i > 0) {
        os << ',';
      }
      const UnsignedWidgetInfo& u = unsigned_nodes[i];
      os << "{\"index\":" << i << ",\"fieldObjNum\":" << u.field_objnum
         << ",\"fieldName\":";
      epdf_baidu::AppendJsonString(os, u.field_name.AsStringView());
      os << ",\"fieldFlags\":" << u.field_flags
         << ",\"hasWidget\":" << (u.has_widget ? "true" : "false")
         << ",\"widgetObjNum\":" << u.widget_objnum
         << ",\"pageIndex\":" << u.page_index << ",\"rect\":[" << u.left << ","
         << u.bottom << "," << u.right << "," << u.top << "]";
      if (!u.lock_action.IsEmpty()) {
        os << ",\"lock\":{\"action\":";
        epdf_baidu::AppendJsonString(os, u.lock_action.AsStringView());
        os << ",\"fields\":[";
        for (size_t f = 0; f < u.lock_fields.size(); ++f) {
          if (f > 0) {
            os << ',';
          }
          epdf_baidu::AppendJsonString(os, u.lock_fields[f].AsStringView());
        }
        os << "]";
        if (u.lock_permission != 0) {
          os << ",\"permission\":" << u.lock_permission;
        }
        os << "}";
      }
      os << "}";
    }
  }
  os << "]}";
  return AllocJsonResult(os.str(), out_size);
}

#if EPDF_BAIDU_HAS_RANGE_COORDINATOR

namespace {

class SparseCacheFile final {
 public:
  SparseCacheFile() = default;
  ~SparseCacheFile() { Close(); }

  SparseCacheFile(const SparseCacheFile&) = delete;
  SparseCacheFile& operator=(const SparseCacheFile&) = delete;

  bool Open(const char* path, uint64_t total_size) {
    if (!path || path[0] == '\0' || total_size == 0 ||
        total_size >
            static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
      return false;
    }
    Close();
    total_size_ = total_size;
#if BUILDFLAG(IS_WIN)
    WideString wpath = WideString::FromUTF8(ByteStringView(path));
    if (wpath.IsEmpty()) {
      return false;
    }
    HANDLE h = ::CreateFileW(
        wpath.c_str(), GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
      return false;
    }
    DWORD bytes_returned = 0;
    (void)::DeviceIoControl(h, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0,
                            &bytes_returned, nullptr);
    LARGE_INTEGER eof = {};
    eof.QuadPart = static_cast<LONGLONG>(total_size);
    if (::SetFilePointerEx(h, eof, nullptr, FILE_BEGIN)) {
      (void)::SetEndOfFile(h);
    }
    handle_ = h;
    return true;
#elif BUILDFLAG(IS_POSIX)
    int flags = O_RDWR | O_CREAT | O_TRUNC;
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
    int fd = open(path, flags, 0600);
    if (fd < 0) {
      return false;
    }
#ifndef O_CLOEXEC
    (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
#endif
    (void)ftruncate(fd, static_cast<off_t>(total_size));
    fd_ = fd;
    return true;
#else
    return false;
#endif
  }

  void Close() {
#if BUILDFLAG(IS_WIN)
    if (handle_) {
      ::CloseHandle(handle_);
      handle_ = nullptr;
    }
#elif BUILDFLAG(IS_POSIX)
    if (fd_ >= 0) {
      close(fd_);
      fd_ = -1;
    }
#endif
  }

  bool WriteAt(uint64_t offset, pdfium::span<const uint8_t> data) {
    if (offset > total_size_ || data.size() > total_size_ - offset) {
      return false;
    }
    if (data.empty()) {
      return true;
    }
    std::lock_guard<std::mutex> io_lock(io_mutex_);
    uint64_t cursor = offset;
    pdfium::span<const uint8_t> rem = data;
    while (!rem.empty()) {
#if BUILDFLAG(IS_WIN)
      if (!handle_) {
        return false;
      }
      const DWORD chunk = static_cast<DWORD>(
          (std::min<size_t>)(rem.size(), 64U * 1024U * 1024U));
      OVERLAPPED ov = {};
      ov.Offset = static_cast<DWORD>(cursor & 0xFFFFFFFFULL);
      ov.OffsetHigh = static_cast<DWORD>(cursor >> 32);
      DWORD written = 0;
      if (!::WriteFile(handle_, rem.data(), chunk, &written, &ov) ||
          written == 0) {
        return false;
      }
      cursor += written;
      rem = rem.subspan(static_cast<size_t>(written));
#elif BUILDFLAG(IS_POSIX)
      if (fd_ < 0) {
        return false;
      }
      ssize_t n =
          pwrite(fd_, rem.data(), rem.size(), static_cast<off_t>(cursor));
      if (n < 0) {
        if (errno == EINTR) {
          continue;
        }
        return false;
      }
      if (n == 0) {
        return false;
      }
      cursor += static_cast<uint64_t>(n);
      rem = rem.subspan(static_cast<size_t>(n));
#else
      return false;
#endif
    }
    return true;
  }

  bool ReadAt(uint64_t offset, pdfium::span<uint8_t> buffer) {
    if (offset > total_size_ || buffer.size() > total_size_ - offset) {
      return false;
    }
    if (buffer.empty()) {
      return true;
    }
    std::lock_guard<std::mutex> io_lock(io_mutex_);
    uint64_t cursor = offset;
    pdfium::span<uint8_t> rem = buffer;
    while (!rem.empty()) {
#if BUILDFLAG(IS_WIN)
      if (!handle_) {
        return false;
      }
      const DWORD chunk = static_cast<DWORD>(
          (std::min<size_t>)(rem.size(), 64U * 1024U * 1024U));
      OVERLAPPED ov = {};
      ov.Offset = static_cast<DWORD>(cursor & 0xFFFFFFFFULL);
      ov.OffsetHigh = static_cast<DWORD>(cursor >> 32);
      DWORD bytes_read = 0;
      if (!::ReadFile(handle_, rem.data(), chunk, &bytes_read, &ov) ||
          bytes_read == 0) {
        return false;
      }
      cursor += bytes_read;
      rem = rem.subspan(static_cast<size_t>(bytes_read));
#elif BUILDFLAG(IS_POSIX)
      if (fd_ < 0) {
        return false;
      }
      ssize_t n =
          pread(fd_, rem.data(), rem.size(), static_cast<off_t>(cursor));
      if (n < 0) {
        if (errno == EINTR) {
          continue;
        }
        return false;
      }
      if (n == 0) {
        return false;
      }
      cursor += static_cast<uint64_t>(n);
      rem = rem.subspan(static_cast<size_t>(n));
#else
      return false;
#endif
    }
    return true;
  }

 private:
  std::mutex io_mutex_;
  uint64_t total_size_ = 0;
#if BUILDFLAG(IS_WIN)
  HANDLE handle_ = nullptr;
#elif BUILDFLAG(IS_POSIX)
  int fd_ = -1;
#endif
};

class CoordinatorCore final {
 public:
  CoordinatorCore(uint64_t total_size, uint32_t chunk_size)
      : total_size_(total_size),
        chunk_size_(chunk_size),
        chunk_count_((total_size - 1) / chunk_size + 1),
        cached_bits_((chunk_count_ + 63) / 64, 0),
        inflight_bits_((chunk_count_ + 63) / 64, 0) {}

  bool Init(const char* cache_path) {
    return file_.Open(cache_path, total_size_);
  }

  uint64_t total_size() const { return total_size_; }

  void Abort(int error_code) {
    std::lock_guard<std::mutex> lock(mutex_);
    aborted_ = true;
    const int code =
        error_code != 0 ? error_code : EPDF_BAIDU_RANGE_ERR_ABORTED;
    if (last_error_code_ == 0) {
      last_error_code_ = code;
    }
    pending_queue_.clear();
    active_requests_.clear();
    std::fill(inflight_bits_.begin(), inflight_bits_.end(), 0);
    ++failure_epoch_;
    request_cv_.notify_all();
    ready_cv_.notify_all();
  }

  void WaitForWaitersToExit() {
    std::unique_lock<std::mutex> lock(mutex_);
    destroy_cv_.wait(lock, [this]() { return active_waiters_ == 0; });
  }

  void SetKeptOnlyMode(bool kept_only) {
    std::lock_guard<std::mutex> lock(mutex_);
    kept_only_mode_ = kept_only;
    if (kept_only) {
      ready_cv_.notify_all();
    }
  }

  bool WaitForRequest(uint64_t* out_request_id,
                      uint64_t* out_offset,
                      uint64_t* out_length) {
    std::unique_lock<std::mutex> lock(mutex_);
    ++active_waiters_;
    WaiterGuard guard(this);

    while (true) {
      if (aborted_) {
        return false;
      }
      if (!pending_queue_.empty()) {
        FetchRequest req = pending_queue_.front();
        pending_queue_.pop_front();
        active_requests_.emplace(req.id, req);
        if (out_request_id) {
          *out_request_id = req.id;
        }
        if (out_offset) {
          *out_offset = req.offset;
        }
        if (out_length) {
          *out_length = req.length;
        }
        return true;
      }
      request_cv_.wait(lock);
    }
  }

  bool WriteRange(uint64_t offset, pdfium::span<const uint8_t> data) {
    if (offset > total_size_ || data.size() > total_size_ - offset) {
      return false;
    }
    if (data.empty()) {
      return true;
    }
    if (!file_.WriteAt(offset, data)) {
      std::lock_guard<std::mutex> lock(mutex_);
      if (last_error_code_ == 0) {
        last_error_code_ = EPDF_BAIDU_RANGE_ERR_IO;
      }
      ++failure_epoch_;
      ready_cv_.notify_all();
      return false;
    }

    const uint64_t end = offset + data.size();
    const uint64_t rem = offset % chunk_size_;
    const uint64_t first_chunk =
        (rem == 0) ? (offset / chunk_size_) : (offset / chunk_size_ + 1);
    const uint64_t end_chunk_excl =
        (end >= total_size_) ? chunk_count_ : (end / chunk_size_);

    if (first_chunk < end_chunk_excl) {
      std::lock_guard<std::mutex> lock(mutex_);
      for (uint64_t c = first_chunk; c < end_chunk_excl; ++c) {
        if (!TestBit(cached_bits_, c)) {
          SetBit(cached_bits_, c);
          ++cached_chunk_count_;
        }
        ClearBit(inflight_bits_, c);
      }
      for (auto it = active_requests_.begin();
           it != active_requests_.end();) {
        if (AreChunksCachedLocked(it->second.start_chunk,
                                  it->second.end_chunk_excl)) {
          it = active_requests_.erase(it);
        } else {
          ++it;
        }
      }
      ready_cv_.notify_all();
    }
    return true;
  }

  void FailRequest(uint64_t request_id, int error_code, int http_status) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = active_requests_.find(request_id);
    if (it != active_requests_.end()) {
      for (uint64_t c = it->second.start_chunk; c < it->second.end_chunk_excl;
           ++c) {
        ClearBit(inflight_bits_, c);
      }
      active_requests_.erase(it);
    }
    if (error_code != 0) {
      last_error_code_ = error_code;
      last_http_status_ = http_status;
    }
    ++failure_epoch_;
    ready_cv_.notify_all();
  }

  int ConsumeError(int* out_http_status) {
    std::lock_guard<std::mutex> lock(mutex_);
    const int err = last_error_code_;
    if (out_http_status) {
      *out_http_status = last_http_status_;
    }
    last_error_code_ = 0;
    last_http_status_ = 0;
    return err;
  }

  bool IsRangeCached(uint64_t offset, uint64_t length) {
    if (offset > total_size_ || length > total_size_ - offset) {
      return false;
    }
    if (length == 0) {
      return true;
    }
    const uint64_t c0 = offset / chunk_size_;
    const uint64_t c1_excl = (offset + length - 1) / chunk_size_ + 1;
    std::lock_guard<std::mutex> lock(mutex_);
    return AreChunksCachedLocked(c0, c1_excl);
  }

  void GetCachedStats(uint64_t* out_cached, uint64_t* out_total) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (out_cached) {
      *out_cached = cached_chunk_count_;
    }
    if (out_total) {
      *out_total = chunk_count_;
    }
  }

  bool ReadCached(uint64_t offset, pdfium::span<uint8_t> buffer) {
    if (offset > total_size_ || buffer.size() > total_size_ - offset) {
      return false;
    }
    if (buffer.empty()) {
      return true;
    }
    const uint64_t c0 = offset / chunk_size_;
    const uint64_t c1_excl = (offset + buffer.size() - 1) / chunk_size_ + 1;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!AreChunksCachedLocked(c0, c1_excl)) {
        return false;
      }
    }
    return file_.ReadAt(offset, buffer);
  }

  bool ReadRange(uint64_t offset, pdfium::span<uint8_t> buffer) {
    if (offset > total_size_ || buffer.size() > total_size_ - offset) {
      return false;
    }
    if (buffer.empty()) {
      return true;
    }
    const uint64_t c0 = offset / chunk_size_;
    const uint64_t c1_excl = (offset + buffer.size() - 1) / chunk_size_ + 1;

    std::unique_lock<std::mutex> lock(mutex_);
    const uint64_t start_failure_epoch = failure_epoch_;
    while (true) {
      if (AreChunksCachedLocked(c0, c1_excl)) {
        lock.unlock();
        return file_.ReadAt(offset, buffer);
      }
      if (aborted_ || kept_only_mode_ ||
          failure_epoch_ != start_failure_epoch) {
        return false;
      }
      if (EnqueueMissingLocked(c0, c1_excl)) {
        request_cv_.notify_one();
      }
      ready_cv_.wait(lock);
    }
  }

  std::string GetMissingRangesJson(uint64_t offset,
                                   uint64_t length,
                                   uint32_t max_ranges) {
    std::ostringstream os;
    os << '[';
    if (offset < total_size_ && length > 0) {
      const uint64_t clamped_len = (std::min)(length, total_size_ - offset);
      const uint64_t c0 = offset / chunk_size_;
      const uint64_t c1_excl = (offset + clamped_len - 1) / chunk_size_ + 1;
      std::lock_guard<std::mutex> lock(mutex_);
      bool first = true;
      uint32_t emitted = 0;
      uint64_t c = c0;
      while (c < c1_excl) {
        if ((c & 63ULL) == 0 && c + 64 <= c1_excl &&
            cached_bits_[c >> 6] == ~0ULL) {
          c += 64;
          continue;
        }
        if (TestBit(cached_bits_, c)) {
          ++c;
          continue;
        }
        const uint64_t run_start = c;
        while (c < c1_excl && !TestBit(cached_bits_, c)) {
          ++c;
        }
        const uint64_t byte_start = run_start * chunk_size_;
        const uint64_t byte_end = (std::min)(total_size_, c * chunk_size_);
        if (!first) {
          os << ',';
        }
        first = false;
        os << "{\"offset\":" << byte_start
           << ",\"length\":" << (byte_end - byte_start) << '}';
        ++emitted;
        if (max_ranges > 0 && emitted >= max_ranges) {
          break;
        }
      }
    }
    os << ']';
    return os.str();
  }

 private:
  class WaiterGuard final {
   public:
    explicit WaiterGuard(CoordinatorCore* core) : self_(core) {}
    WaiterGuard(const WaiterGuard&) = delete;
    WaiterGuard& operator=(const WaiterGuard&) = delete;
    ~WaiterGuard() {
      if (self_) {
        --self_->active_waiters_;
        self_->destroy_cv_.notify_all();
      }
    }

   private:
    CoordinatorCore* self_ = nullptr;
  };

  struct FetchRequest {
    uint64_t id = 0;
    uint64_t offset = 0;
    uint64_t length = 0;
    uint64_t start_chunk = 0;
    uint64_t end_chunk_excl = 0;
  };

  static bool TestBit(const std::vector<uint64_t>& bits, uint64_t idx) {
    return (bits[idx >> 6] & (1ULL << (idx & 63ULL))) != 0;
  }

  static void SetBit(std::vector<uint64_t>& bits, uint64_t idx) {
    bits[idx >> 6] |= (1ULL << (idx & 63ULL));
  }

  static void ClearBit(std::vector<uint64_t>& bits, uint64_t idx) {
    bits[idx >> 6] &= ~(1ULL << (idx & 63ULL));
  }

  bool AreChunksCachedLocked(uint64_t c0, uint64_t c1_excl) const {
    for (uint64_t c = c0; c < c1_excl; ++c) {
      if (!TestBit(cached_bits_, c)) {
        return false;
      }
    }
    return true;
  }

  bool EnqueueMissingLocked(uint64_t c0, uint64_t c1_excl) {
    bool pushed = false;
    uint64_t c = c0;
    while (c < c1_excl) {
      if (TestBit(cached_bits_, c) || TestBit(inflight_bits_, c)) {
        ++c;
        continue;
      }
      const uint64_t run_start = c;
      while (c < c1_excl && !TestBit(cached_bits_, c) &&
             !TestBit(inflight_bits_, c)) {
        SetBit(inflight_bits_, c);
        ++c;
      }
      const uint64_t byte_start = run_start * chunk_size_;
      const uint64_t byte_end = (std::min)(total_size_, c * chunk_size_);
      pending_queue_.push_back(FetchRequest{
          next_request_id_++,
          byte_start,
          byte_end - byte_start,
          run_start,
          c,
      });
      pushed = true;
    }
    return pushed;
  }

  SparseCacheFile file_;
  const uint64_t total_size_;
  const uint32_t chunk_size_;
  const uint64_t chunk_count_;

  std::mutex mutex_;
  std::condition_variable request_cv_;
  std::condition_variable ready_cv_;
  std::condition_variable destroy_cv_;

  std::vector<uint64_t> cached_bits_;
  std::vector<uint64_t> inflight_bits_;
  uint64_t cached_chunk_count_ = 0;
  bool kept_only_mode_ = false;
  bool aborted_ = false;
  int last_error_code_ = 0;
  int last_http_status_ = 0;
  uint64_t failure_epoch_ = 0;
  uint64_t next_request_id_ = 1;
  uint32_t active_waiters_ = 0;
  std::deque<FetchRequest> pending_queue_;
  std::unordered_map<uint64_t, FetchRequest> active_requests_;
};

struct RangeCoordinatorHandle {
  std::shared_ptr<CoordinatorCore> core;
};

class EpdfRangeStream final : public IFX_SeekableReadStream {
 public:
  CONSTRUCT_VIA_MAKE_RETAIN;

  FX_FILESIZE GetSize() override {
    return static_cast<FX_FILESIZE>(core_->total_size());
  }

  bool ReadBlockAtOffset(pdfium::span<uint8_t> buffer,
                         FX_FILESIZE offset) override {
    if (offset < 0) {
      return false;
    }
    return core_->ReadRange(static_cast<uint64_t>(offset), buffer);
  }

  bool IsRangeCached(uint64_t offset, uint64_t length) const {
    return core_->IsRangeCached(offset, length);
  }

  bool ReadCachedOnly(pdfium::span<uint8_t> buffer, FX_FILESIZE offset) const {
    if (offset < 0) {
      return false;
    }
    return core_->ReadCached(static_cast<uint64_t>(offset), buffer);
  }

 private:
  explicit EpdfRangeStream(std::shared_ptr<CoordinatorCore> core)
      : core_(std::move(core)) {}
  ~EpdfRangeStream() override = default;

  std::shared_ptr<CoordinatorCore> core_;
};

struct RangeStreamHandle {
  RetainPtr<EpdfRangeStream> stream;
};

class StreamProberFileAvail final : public CPDF_DataAvail::FileAvail {
 public:
  explicit StreamProberFileAvail(RetainPtr<EpdfRangeStream> stream)
      : stream_(std::move(stream)) {}
  ~StreamProberFileAvail() override = default;

  bool IsDataAvail(FX_FILESIZE offset, size_t size) override {
    if (!stream_ || offset < 0) {
      return false;
    }
    return stream_->IsRangeCached(static_cast<uint64_t>(offset),
                                  static_cast<uint64_t>(size));
  }

 private:
  RetainPtr<EpdfRangeStream> stream_;
};

class StreamProberFileRead final : public IFX_SeekableReadStream {
 public:
  CONSTRUCT_VIA_MAKE_RETAIN;

  FX_FILESIZE GetSize() override { return stream_ ? stream_->GetSize() : 0; }

  bool ReadBlockAtOffset(pdfium::span<uint8_t> buffer,
                         FX_FILESIZE offset) override {
    if (!stream_ || buffer.empty() || offset < 0) {
      return false;
    }
    return stream_->ReadCachedOnly(buffer, offset);
  }

 private:
  explicit StreamProberFileRead(RetainPtr<EpdfRangeStream> stream)
      : stream_(std::move(stream)) {}
  ~StreamProberFileRead() override = default;

  RetainPtr<EpdfRangeStream> stream_;
};

}  // namespace

#endif  // EPDF_BAIDU_HAS_RANGE_COORDINATOR

FPDF_EXPORT void* FPDF_CALLCONV
EPDFBaidu_RangeCoordinatorCreate(FPDF_BYTESTRING cache_file_path,
                                 uint64_t total_size,
                                 unsigned int chunk_size,
                                 FPDF_BOOL* out_already_populated) {
  if (out_already_populated) {
    *out_already_populated = 0;
  }
#if EPDF_BAIDU_HAS_RANGE_COORDINATOR
  if (!cache_file_path || cache_file_path[0] == '\0' || total_size == 0 ||
      chunk_size == 0) {
    return nullptr;
  }
  auto core = std::make_shared<CoordinatorCore>(total_size, chunk_size);
  if (!core->Init(cache_file_path)) {
    return nullptr;
  }
  return new RangeCoordinatorHandle{std::move(core)};
#else
  (void)cache_file_path;
  (void)total_size;
  (void)chunk_size;
  return nullptr;
#endif
}

FPDF_EXPORT void FPDF_CALLCONV
EPDFBaidu_RangeCoordinatorDestroy(void* coordinator) {
#if EPDF_BAIDU_HAS_RANGE_COORDINATOR
  auto* handle = static_cast<RangeCoordinatorHandle*>(coordinator);
  if (!handle) {
    return;
  }
  if (handle->core) {
    handle->core->Abort(EPDF_BAIDU_RANGE_ERR_ABORTED);
    handle->core->WaitForWaitersToExit();
  }
  delete handle;
#else
  (void)coordinator;
#endif
}

FPDF_EXPORT void FPDF_CALLCONV
EPDFBaidu_RangeCoordinatorAbort(void* coordinator, int error_code) {
#if EPDF_BAIDU_HAS_RANGE_COORDINATOR
  auto* handle = static_cast<RangeCoordinatorHandle*>(coordinator);
  if (handle && handle->core) {
    handle->core->Abort(error_code);
  }
#else
  (void)coordinator;
  (void)error_code;
#endif
}

FPDF_EXPORT void FPDF_CALLCONV
EPDFBaidu_RangeCoordinatorSetKeptOnlyMode(void* coordinator,
                                          FPDF_BOOL kept_only) {
#if EPDF_BAIDU_HAS_RANGE_COORDINATOR
  auto* handle = static_cast<RangeCoordinatorHandle*>(coordinator);
  if (handle && handle->core) {
    handle->core->SetKeptOnlyMode(!!kept_only);
  }
#else
  (void)coordinator;
  (void)kept_only;
#endif
}

FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_RangeCoordinatorWaitForRequest(void* coordinator,
                                         uint64_t* out_request_id,
                                         uint64_t* out_offset,
                                         uint64_t* out_length) {
#if EPDF_BAIDU_HAS_RANGE_COORDINATOR
  auto* handle = static_cast<RangeCoordinatorHandle*>(coordinator);
  if (!handle || !handle->core) {
    return 0;
  }
  return handle->core->WaitForRequest(out_request_id, out_offset, out_length)
             ? 1
             : 0;
#else
  (void)coordinator;
  (void)out_request_id;
  (void)out_offset;
  (void)out_length;
  return 0;
#endif
}

FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_RangeCoordinatorWriteRange(void* coordinator,
                                     uint64_t offset,
                                     const void* buffer,
                                     unsigned int length) {
#if EPDF_BAIDU_HAS_RANGE_COORDINATOR
  auto* handle = static_cast<RangeCoordinatorHandle*>(coordinator);
  if (!handle || !handle->core) {
    return 0;
  }
  if (length == 0) {
    return 1;
  }
  if (!buffer) {
    return 0;
  }
  auto data = UNSAFE_BUFFERS(
      pdfium::span(static_cast<const uint8_t*>(buffer), length));
  return handle->core->WriteRange(offset, data) ? 1 : 0;
#else
  (void)coordinator;
  (void)offset;
  (void)buffer;
  (void)length;
  return 0;
#endif
}

FPDF_EXPORT void FPDF_CALLCONV
EPDFBaidu_RangeCoordinatorFailRequest(void* coordinator,
                                      uint64_t request_id,
                                      int error_code,
                                      int http_status) {
#if EPDF_BAIDU_HAS_RANGE_COORDINATOR
  auto* handle = static_cast<RangeCoordinatorHandle*>(coordinator);
  if (handle && handle->core) {
    handle->core->FailRequest(request_id, error_code, http_status);
  }
#else
  (void)coordinator;
  (void)request_id;
  (void)error_code;
  (void)http_status;
#endif
}

FPDF_EXPORT int FPDF_CALLCONV
EPDFBaidu_RangeCoordinatorConsumeError(void* coordinator,
                                       int* out_http_status) {
#if EPDF_BAIDU_HAS_RANGE_COORDINATOR
  auto* handle = static_cast<RangeCoordinatorHandle*>(coordinator);
  if (!handle || !handle->core) {
    if (out_http_status) {
      *out_http_status = 0;
    }
    return 0;
  }
  return handle->core->ConsumeError(out_http_status);
#else
  (void)coordinator;
  if (out_http_status) {
    *out_http_status = 0;
  }
  return 0;
#endif
}

FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_RangeCoordinatorIsRangeCached(void* coordinator,
                                        uint64_t offset,
                                        uint64_t length) {
#if EPDF_BAIDU_HAS_RANGE_COORDINATOR
  auto* handle = static_cast<RangeCoordinatorHandle*>(coordinator);
  if (!handle || !handle->core) {
    return 0;
  }
  return handle->core->IsRangeCached(offset, length) ? 1 : 0;
#else
  (void)coordinator;
  (void)offset;
  (void)length;
  return 0;
#endif
}

FPDF_EXPORT void FPDF_CALLCONV
EPDFBaidu_RangeCoordinatorGetCachedStats(void* coordinator,
                                         uint64_t* out_cached_chunks,
                                         uint64_t* out_total_chunks) {
#if EPDF_BAIDU_HAS_RANGE_COORDINATOR
  auto* handle = static_cast<RangeCoordinatorHandle*>(coordinator);
  if (!handle || !handle->core) {
    if (out_cached_chunks) {
      *out_cached_chunks = 0;
    }
    if (out_total_chunks) {
      *out_total_chunks = 0;
    }
    return;
  }
  handle->core->GetCachedStats(out_cached_chunks, out_total_chunks);
#else
  (void)coordinator;
  if (out_cached_chunks) {
    *out_cached_chunks = 0;
  }
  if (out_total_chunks) {
    *out_total_chunks = 0;
  }
#endif
}

FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_RangeCoordinatorReadCached(void* coordinator,
                                     uint64_t offset,
                                     void* out_buffer,
                                     unsigned int length) {
#if EPDF_BAIDU_HAS_RANGE_COORDINATOR
  auto* handle = static_cast<RangeCoordinatorHandle*>(coordinator);
  if (!handle || !handle->core) {
    return 0;
  }
  if (length == 0) {
    return 1;
  }
  if (!out_buffer) {
    return 0;
  }
  auto dst = UNSAFE_BUFFERS(
      pdfium::span(static_cast<uint8_t*>(out_buffer), length));
  return handle->core->ReadCached(offset, dst) ? 1 : 0;
#else
  (void)coordinator;
  (void)offset;
  (void)out_buffer;
  (void)length;
  return 0;
#endif
}

FPDF_EXPORT void* FPDF_CALLCONV
EPDFBaidu_RangeCoordinatorGetMissingRangesToOwnedBuffer(
    void* coordinator,
    uint64_t offset,
    uint64_t length,
    unsigned int max_ranges,
    unsigned long* out_size) {
#if EPDF_BAIDU_HAS_RANGE_COORDINATOR
  auto* handle = static_cast<RangeCoordinatorHandle*>(coordinator);
  if (!handle || !handle->core) {
    return AllocJsonResult("[]", out_size);
  }
  return AllocJsonResult(
      handle->core->GetMissingRangesJson(offset, length, max_ranges), out_size);
#else
  (void)coordinator;
  (void)offset;
  (void)length;
  (void)max_ranges;
  return AllocJsonResult("[]", out_size);
#endif
}

FPDF_EXPORT void* FPDF_CALLCONV
EPDFBaidu_RangeStreamCreate(void* coordinator) {
#if EPDF_BAIDU_HAS_RANGE_COORDINATOR
  auto* handle = static_cast<RangeCoordinatorHandle*>(coordinator);
  if (!handle || !handle->core) {
    return nullptr;
  }
  return new RangeStreamHandle{
      pdfium::MakeRetain<EpdfRangeStream>(handle->core)};
#else
  (void)coordinator;
  return nullptr;
#endif
}

FPDF_EXPORT void FPDF_CALLCONV
EPDFBaidu_RangeStreamDestroy(void* range_stream) {
#if EPDF_BAIDU_HAS_RANGE_COORDINATOR
  std::unique_ptr<RangeStreamHandle>(
      static_cast<RangeStreamHandle*>(range_stream));
#else
  (void)range_stream;
#endif
}

FPDF_EXPORT void* FPDF_CALLCONV
EPDFBaidu_RangeProberCreateFromStream(void* range_stream,
                                      FPDF_BYTESTRING password) {
#if EPDF_BAIDU_HAS_RANGE_COORDINATOR
  auto* handle = static_cast<RangeStreamHandle*>(range_stream);
  if (!handle || !handle->stream) {
    return nullptr;
  }
  auto state = std::make_unique<RangeProberState>();
  state->file_avail = std::make_unique<StreamProberFileAvail>(handle->stream);
  state->file_read = pdfium::MakeRetain<StreamProberFileRead>(handle->stream);
  state->data_avail = std::make_unique<CPDF_DataAvail>(state->file_avail.get(),
                                                       state->file_read);
  state->password = password ? ByteString(password) : ByteString();
  return state.release();
#else
  (void)range_stream;
  (void)password;
  return nullptr;
#endif
}

FPDF_EXPORT FPDF_DOCUMENT FPDF_CALLCONV
EPDFBaidu_LoadCustomDocumentFromRangeStream(void* range_stream,
                                            FPDF_BYTESTRING password) {
#if EPDF_BAIDU_HAS_RANGE_COORDINATOR
  auto* handle = static_cast<RangeStreamHandle*>(range_stream);
  if (!handle || !handle->stream) {
    ProcessParseError(CPDF_Parser::FILE_ERROR);
    return nullptr;
  }
  auto document = std::make_unique<CPDF_Document>(
      std::make_unique<CPDF_DocRenderData>(),
      std::make_unique<CPDF_DocPageData>());
  CPDF_Parser::Error error = document->LoadDoc(handle->stream, password);
  if (error != CPDF_Parser::SUCCESS) {
    ProcessParseError(error);
    return nullptr;
  }
  ReportUnsupportedFeatures(document.get());
  return FPDFDocumentFromCPDFDocument(document.release());
#else
  (void)range_stream;
  (void)password;
  ProcessParseError(CPDF_Parser::FILE_ERROR);
  return nullptr;
#endif
}

FPDF_EXPORT EPDF_BASE_DOCUMENT FPDF_CALLCONV
EPDFBaidu_LoadBaseDocumentFromRangeStream(void* range_stream,
                                          FPDF_BYTESTRING password) {
#if EPDF_BAIDU_HAS_RANGE_COORDINATOR
  auto* handle = static_cast<RangeStreamHandle*>(range_stream);
  if (!handle || !handle->stream) {
    ProcessParseError(CPDF_Parser::FILE_ERROR);
    return nullptr;
  }
  RetainPtr<CPDF_BaseDocument> base = pdfium::MakeRetain<CPDF_BaseDocument>();
  CPDF_Parser::Error error = base->LoadBaseDoc(handle->stream, password);
  if (error != CPDF_Parser::SUCCESS) {
    ProcessParseError(error);
    return nullptr;
  }
  return reinterpret_cast<EPDF_BASE_DOCUMENT>(base.Leak());
#else
  (void)range_stream;
  (void)password;
  ProcessParseError(CPDF_Parser::FILE_ERROR);
  return nullptr;
#endif
}
