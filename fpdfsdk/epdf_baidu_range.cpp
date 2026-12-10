// Copyright 2026 Baidu Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "public/epdf_baidu_range.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <utility>
#include <vector>

#include "constants/catalog.h"
#include "core/fpdfapi/page/cpdf_docpagedata.h"
#include "core/fpdfapi/parser/cpdf_array.h"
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
#include "core/fxcrt/fx_safe_types.h"
#include "core/fxcrt/fx_stream.h"
#include "core/fxcrt/numerics/safe_conversions.h"
#include "core/fxcrt/retain_ptr.h"
#include "core/fxcrt/unowned_ptr_exclusion.h"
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

  std::unique_ptr<ProberFileAvail> file_avail;
  RetainPtr<ProberFileAccess> file_read;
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
