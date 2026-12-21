// Copyright 2026 Baidu Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "public/epdf_baidu_ppo.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <utility>
#include <vector>

#include "core/fdrm/fx_crypt_sha.h"
#include "core/fpdfapi/edit/cpdf_stringarchivestream.h"
#include "core/fpdfapi/page/cpdf_page.h"
#include "core/fpdfapi/parser/cpdf_array.h"
#include "core/fpdfapi/parser/cpdf_base_document.h"
#include "core/fpdfapi/parser/cpdf_dictionary.h"
#include "core/fpdfapi/parser/cpdf_document.h"
#include "core/fpdfapi/parser/cpdf_document_view_scope.h"
#include "core/fpdfapi/parser/cpdf_layer_document.h"
#include "core/fpdfapi/parser/cpdf_name.h"
#include "core/fpdfapi/parser/cpdf_null.h"
#include "core/fpdfapi/parser/cpdf_number.h"
#include "core/fpdfapi/parser/cpdf_reference.h"
#include "core/fpdfapi/parser/cpdf_stream.h"
#include "core/fpdfapi/parser/cpdf_string.h"
#include "core/fpdfapi/parser/fpdf_parser_decode.h"
#include "core/fpdfdoc/cpdf_nametree.h"
#include "core/fxcrt/bytestring.h"
#include "core/fxcrt/data_vector.h"
#include "core/fxcrt/fx_stream.h"
#include "core/fxcrt/fx_string_wrappers.h"
#include "core/fxcrt/retain_ptr.h"
#include "core/fxcrt/span.h"
#include "core/fxcrt/widestring.h"
#include "fpdfsdk/cpdfsdk_helpers.h"
#include "fpdfsdk/epdf_object_helpers.h"
#include "fpdfsdk/epdf_outline_helpers.h"
#include "fpdfsdk/epdf_ppo_internal.h"
#include "public/epdf_save.h"
#include "public/fpdf_edit.h"
#include "public/fpdf_save.h"

namespace {

uint32_t RefOrObjNum(const CPDF_Object* obj) {
  if (!obj) {
    return 0;
  }
  if (const CPDF_Reference* ref = obj->AsReference()) {
    return ref->GetRefObjNum();
  }
  return obj->GetObjNum();
}

bool IsImmutableDeduplicableStream(const CPDF_Stream* stream) {
  if (!stream) {
    return false;
  }
  RetainPtr<const CPDF_Dictionary> dict = stream->GetDict();
  if (!dict) {
    return false;
  }
  const ByteString type = dict->GetNameFor("Type");
  const ByteString subtype = dict->GetNameFor("Subtype");
  if (type == "Page" || type == "Metadata" || subtype == "Form" ||
      subtype == "XML") {
    return false;
  }
  if (subtype == "Image" || subtype == "Type1C" || subtype == "CIDFontType0C" ||
      subtype == "OpenType") {
    return true;
  }
  // TrueType / Type1 / CFF font streams often carry /Length1 (or /Length2 /
  // /Length3) without /Subtype, and ICC profiles carry /N or /Alternate.
  return dict->KeyExist("Length1") || dict->KeyExist("N");
}

// Canonical sorted dict keys (excluding /Length which stays consistent with
// stored raw bytes) so identical streams with matching filters dedup safely.
// Empty when |stream| has no dictionary.
ByteString StreamHeaderKey(const CPDF_Stream* stream) {
  RetainPtr<const CPDF_Dictionary> dict = stream->GetDict();
  if (!dict) {
    return {};
  }
  std::vector<ByteString> keys;
  {
    CPDF_DictionaryLocker locker(dict);
    for (const auto& [k, v] : locker) {
      if (k != "Length") {
        keys.push_back(k);
      }
    }
  }
  std::sort(keys.begin(), keys.end());

  fxcrt::ostringstream header;
  CPDF_StringArchiveStream archive(&header);
  for (const ByteString& k : keys) {
    RetainPtr<const CPDF_Object> v = dict->GetObjectFor(k.AsStringView());
    // Skip dictionaries containing indirect references (e.g., /SMask pointing to
    // another object whose number may differ across imports) unless direct.
    if (v && v->IsReference()) {
      archive.WriteString(k.AsStringView());
      archive.WriteString(":REF:");
      archive.WriteDWord(v->AsReference()->GetRefObjNum());
      continue;
    }
    archive.WriteString(k.AsStringView());
    archive.WriteString(":");
    if (v) {
      v->WriteTo(&archive, nullptr);
    }
    archive.WriteString(";");
  }
  archive.WriteString("#");
  archive.WriteString(ByteString::FormatInteger(
                          static_cast<int>(std::min<size_t>(
                              stream->GetRawSize(),
                              static_cast<size_t>(std::numeric_limits<int>::max()))))
                          .AsStringView());
  return ByteString(header);
}

ByteString ComputeStreamFingerprint(const CPDF_Stream* stream,
                                    const ByteString& header_key) {
  if (header_key.IsEmpty()) {
    return {};
  }
  CryptSha2Context ctx;
  CryptSha256Start(&ctx);
  CryptSha256Update(&ctx, header_key.unsigned_span());
  static constexpr uint8_t kSep = 0;
  CryptSha256Update(&ctx, pdfium::span_from_ref(kSep));

  DataVector<uint8_t> temp;
  if (stream->IsMemoryBased()) {
    CryptSha256Update(&ctx, stream->GetInMemoryRawData());
  } else {
    temp = stream->ReadAllRawData();
    CryptSha256Update(&ctx, temp);
  }

  std::array<uint8_t, 32> digest = {};
  CryptSha256Finish(&ctx, digest);
  return ByteString(ByteStringView(pdfium::as_chars(pdfium::span(digest))));
}

// The read-only view a file-backed stream reads its bytes through, or null.
// Two streams sharing one view (a copy shares its source's) hold the same
// bytes, so they can be matched without reading them.
const IFX_SeekableReadStream* SharedViewOf(const CPDF_Stream* stream) {
  RetainPtr<IFX_SeekableReadStream> view = stream->BackingView();
  return view.Get();
}

RetainPtr<CPDF_Array> RemapDestArray(const CPDF_Array* src_dest,
                                     CPDF_Document* dest_doc,
                                     const std::map<uint32_t, uint32_t>& page_map) {
  if (!src_dest || src_dest->IsEmpty()) {
    return nullptr;
  }
  const CPDF_Reference* page_ref = ToReference(src_dest->GetObjectAt(0).Get());
  if (!page_ref) {
    return nullptr;
  }
  auto it = page_map.find(page_ref->GetRefObjNum());
  if (it == page_map.end()) {
    return nullptr;
  }
  RetainPtr<CPDF_Array> copy = pdfium::MakeRetain<CPDF_Array>();
  copy->AppendNew<CPDF_Reference>(dest_doc, it->second);
  for (size_t i = 1; i < src_dest->size(); ++i) {
    if (RetainPtr<const CPDF_Object> item = src_dest->GetObjectAt(i)) {
      if (!item->IsReference()) {
        copy->Append(item->Clone());
      }
    }
  }
  return copy;
}

RetainPtr<const CPDF_Array> ResolveNamedDestInSrc(CPDF_Document* src,
                                                  const CPDF_Object* dest_obj) {
  if (!dest_obj) {
    return nullptr;
  }
  if (dest_obj->IsArray()) {
    return pdfium::WrapRetain(dest_obj->AsArray());
  }
  ByteString name;
  if (dest_obj->IsName() || dest_obj->IsString()) {
    name = dest_obj->GetString();
  } else {
    return nullptr;
  }
  RetainPtr<const CPDF_Array> arr = CPDF_NameTree::LookupNamedDest(src, name);
  if (arr) {
    return arr;
  }
  const CPDF_Dictionary* root = src->GetRoot();
  RetainPtr<const CPDF_Dictionary> old_dests =
      root ? root->GetDictFor("Dests") : nullptr;
  if (old_dests) {
    RetainPtr<const CPDF_Object> val = old_dests->GetDirectObjectFor(name.AsStringView());
    if (val && val->IsArray()) {
      return pdfium::WrapRetain(val->AsArray());
    }
    if (val && val->IsDictionary()) {
      return val->AsDictionary()->GetArrayFor("D");
    }
  }
  return nullptr;
}

void MigrateNamedDests(CPDF_Document* src,
                       CPDF_Document* dest,
                       const std::map<uint32_t, uint32_t>& page_map) {
  if (page_map.empty()) {
    return;
  }
  std::unique_ptr<CPDF_NameTree> src_tree =
      CPDF_NameTree::CreateForReading(src, "Dests");
  std::vector<std::pair<WideString, RetainPtr<CPDF_Array>>> to_add;
  if (src_tree) {
    const size_t count = src_tree->GetCount();
    for (size_t i = 0; i < count; ++i) {
      WideString key;
      RetainPtr<const CPDF_Object> val = src_tree->LookupValueAndName(i, &key);
      if (key.IsEmpty() || !val) {
        continue;
      }
      RetainPtr<const CPDF_Object> direct = val->GetDirect();
      RetainPtr<const CPDF_Array> arr =
          direct && direct->IsDictionary()
              ? direct->AsDictionary()->GetArrayFor("D")
              : ToArray(direct);
      if (RetainPtr<CPDF_Array> remapped = RemapDestArray(arr.Get(), dest, page_map)) {
        to_add.emplace_back(std::move(key), std::move(remapped));
      }
    }
  }
  // Legacy PDF 1.1 /Root /Dests dictionary.
  if (const CPDF_Dictionary* src_root = src->GetRoot()) {
    if (RetainPtr<const CPDF_Dictionary> legacy = src_root->GetDictFor("Dests")) {
      std::vector<std::pair<ByteString, RetainPtr<const CPDF_Array>>> entries;
      {
        CPDF_DictionaryLocker locker(legacy);
        for (const auto& [k, v] : locker) {
          RetainPtr<const CPDF_Object> direct = v ? v->GetDirect() : nullptr;
          RetainPtr<const CPDF_Array> arr =
              direct && direct->IsDictionary()
                  ? direct->AsDictionary()->GetArrayFor("D")
                  : ToArray(direct);
          if (arr) {
            entries.emplace_back(k, std::move(arr));
          }
        }
      }
      for (const auto& [k, arr] : entries) {
        if (RetainPtr<CPDF_Array> remapped = RemapDestArray(arr.Get(), dest, page_map)) {
          to_add.emplace_back(PDF_DecodeText(k.unsigned_span()),
                              std::move(remapped));
        }
      }
    }
  }
  if (to_add.empty()) {
    return;
  }
  std::unique_ptr<CPDF_NameTree> dest_tree =
      CPDF_NameTree::CreateWithRootNameArray(dest, "Dests");
  if (!dest_tree) {
    return;
  }
  for (auto& [key, arr] : to_add) {
    if (!dest_tree->LookupValue(key)) {
      dest_tree->AddValueAndName(std::move(arr), key);
    }
  }
}

struct CopiedOutlineTree {
  uint32_t new_objnum = 0;
  std::vector<CopiedOutlineTree> children;
};

RetainPtr<CPDF_Array> ResolveOutlineItemDest(
    CPDF_Document* src,
    CPDF_Document* dest,
    const CPDF_Dictionary* src_item,
    const std::map<uint32_t, uint32_t>& page_map) {
  if (!src_item) {
    return nullptr;
  }
  if (RetainPtr<const CPDF_Object> d = src_item->GetDirectObjectFor("Dest")) {
    if (RetainPtr<const CPDF_Array> resolved = ResolveNamedDestInSrc(src, d.Get())) {
      return RemapDestArray(resolved.Get(), dest, page_map);
    }
  }
  if (RetainPtr<const CPDF_Dictionary> action = src_item->GetDictFor("A")) {
    if (action->GetNameFor("S") == "GoTo") {
      if (RetainPtr<const CPDF_Object> d = action->GetDirectObjectFor("D")) {
        if (RetainPtr<const CPDF_Array> resolved =
                ResolveNamedDestInSrc(src, d.Get())) {
          return RemapDestArray(resolved.Get(), dest, page_map);
        }
      }
    }
  }
  return nullptr;
}

std::optional<CopiedOutlineTree> CopyMatchingOutlineNode(
    CPDF_Document* src,
    CPDF_Document* dest,
    const CPDF_Dictionary* src_dict,
    uint32_t src_objnum,
    const std::map<uint32_t, uint32_t>& page_map,
    int depth) {
  if (!src_dict || depth > 64) {
    return std::nullopt;
  }
  std::vector<CopiedOutlineTree> child_nodes;
  for (const epdf::OutlineChild& child :
       epdf::OutlineChildrenOf(src, src_objnum)) {
    if (!child.objnum || !child.dict) {
      continue;
    }
    if (auto copied = CopyMatchingOutlineNode(
            src, dest, child.dict.Get(), child.objnum, page_map, depth + 1)) {
      child_nodes.push_back(std::move(*copied));
    }
  }

  RetainPtr<CPDF_Array> remapped_dest =
      ResolveOutlineItemDest(src, dest, src_dict, page_map);
  if (!remapped_dest && child_nodes.empty()) {
    return std::nullopt;
  }

  RetainPtr<CPDF_Dictionary> node = dest->NewIndirect<CPDF_Dictionary>();
  if (RetainPtr<const CPDF_Object> title = src_dict->GetDirectObjectFor("Title")) {
    node->SetFor("Title", title->Clone());
  } else {
    node->SetNewFor<CPDF_String>("Title");
  }
  if (remapped_dest) {
    node->SetFor("Dest", std::move(remapped_dest));
  }
  if (RetainPtr<const CPDF_Object> c = src_dict->GetDirectObjectFor("C")) {
    if (c->IsArray()) {
      node->SetFor("C", c->Clone());
    }
  }
  if (src_dict->KeyExist("F")) {
    node->SetNewFor<CPDF_Number>("F", src_dict->GetIntegerFor("F"));
  }
  if (src_dict->GetIntegerFor("Count") < 0) {
    node->SetNewFor<CPDF_Number>("Count", -1);
  }

  CopiedOutlineTree result;
  result.new_objnum = node->GetObjNum();
  result.children = std::move(child_nodes);
  return result;
}

void AttachOutlineChildren(CPDF_Document* dest,
                           uint32_t parent_objnum,
                           const std::vector<CopiedOutlineTree>& nodes,
                           bool append_to_existing) {
  std::vector<uint32_t> child_nums;
  if (append_to_existing) {
    if (auto existing = epdf::OutlineChildNumbers(dest, parent_objnum)) {
      child_nums = std::move(*existing);
    }
  }
  for (const auto& node : nodes) {
    child_nums.push_back(node.new_objnum);
    if (!node.children.empty()) {
      AttachOutlineChildren(dest, node.new_objnum, node.children, false);
    }
  }
  epdf::WriteOutlineChildren(dest, parent_objnum, child_nums);
}

void MigrateOutlines(CPDF_Document* src,
                     CPDF_Document* dest,
                     const std::map<uint32_t, uint32_t>& page_map) {
  if (page_map.empty()) {
    return;
  }
  std::optional<uint32_t> src_root = epdf::OutlineRootOf(src);
  if (!src_root || *src_root == 0) {
    return;
  }
  std::vector<CopiedOutlineTree> top_items;
  for (const epdf::OutlineChild& child :
       epdf::OutlineChildrenOf(src, *src_root)) {
    if (!child.objnum || !child.dict) {
      continue;
    }
    if (auto copied = CopyMatchingOutlineNode(
            src, dest, child.dict.Get(), child.objnum, page_map, 0)) {
      top_items.push_back(std::move(*copied));
    }
  }
  if (top_items.empty()) {
    return;
  }
  std::optional<uint32_t> dest_root_opt = epdf::OutlineRootOf(dest);
  uint32_t dest_root = dest_root_opt.value_or(0);
  if (dest_root == 0) {
    dest_root = epdf::CreateOutlineRoot(dest);
  }
  if (!dest_root) {
    return;
  }
  AttachOutlineChildren(dest, dest_root, top_items, /*append_to_existing=*/true);
  for (const auto& top : top_items) {
    epdf::RecountOutline(dest, dest_root, top.new_objnum);
  }
}

void MigrateOCProperties(CPDF_Document* src,
                         CPDF_Document* dest,
                         const std::map<uint32_t, uint32_t>& object_map) {
  std::vector<std::pair<uint32_t, uint32_t>> ocg_pairs;
  for (const auto& [src_num, dest_num] : object_map) {
    RetainPtr<const CPDF_Object> obj = dest->GetOrParseIndirectObject(dest_num);
    const CPDF_Dictionary* dict = obj ? obj->AsDictionary() : nullptr;
    if (dict && dict->GetNameFor("Type") == "OCG") {
      ocg_pairs.emplace_back(src_num, dest_num);
    }
  }
  if (ocg_pairs.empty()) {
    return;
  }

  std::set<uint32_t> src_off;
  if (const CPDF_Dictionary* src_root = src->GetRoot()) {
    if (RetainPtr<const CPDF_Dictionary> src_ocprops =
            src_root->GetDictFor("OCProperties")) {
      if (RetainPtr<const CPDF_Dictionary> d = src_ocprops->GetDictFor("D")) {
        if (RetainPtr<const CPDF_Array> off = d->GetArrayFor("OFF")) {
          for (size_t i = 0; i < off->size(); ++i) {
            if (uint32_t num = RefOrObjNum(off->GetObjectAt(i).Get())) {
              src_off.insert(num);
            }
          }
        }
      }
    }
  }

  RetainPtr<CPDF_Dictionary> dest_root = dest->GetMutableRoot();
  if (!dest_root) {
    return;
  }
  RetainPtr<CPDF_Dictionary> oc_props =
      dest_root->GetMutableDictFor("OCProperties");
  if (!oc_props) {
    oc_props = dest_root->SetNewFor<CPDF_Dictionary>("OCProperties");
  }
  RetainPtr<CPDF_Array> ocgs = oc_props->GetMutableArrayFor("OCGs");
  if (!ocgs) {
    ocgs = oc_props->SetNewFor<CPDF_Array>("OCGs");
  }
  RetainPtr<CPDF_Dictionary> d = oc_props->GetMutableDictFor("D");
  if (!d) {
    d = oc_props->SetNewFor<CPDF_Dictionary>("D");
  }
  RetainPtr<CPDF_Array> on_arr = d->GetMutableArrayFor("ON");
  if (!on_arr) {
    on_arr = d->SetNewFor<CPDF_Array>("ON");
  }
  RetainPtr<CPDF_Array> off_arr = d->GetMutableArrayFor("OFF");
  if (!off_arr) {
    off_arr = d->SetNewFor<CPDF_Array>("OFF");
  }

  auto contains_obj = [](const CPDF_Array* arr, uint32_t num) {
    for (size_t i = 0; arr && i < arr->size(); ++i) {
      if (RefOrObjNum(arr->GetObjectAt(i).Get()) == num) {
        return true;
      }
    }
    return false;
  };

  for (const auto& [src_num, dest_num] : ocg_pairs) {
    if (!contains_obj(ocgs.Get(), dest_num)) {
      ocgs->AppendNew<CPDF_Reference>(dest, dest_num);
    }
    if (src_off.contains(src_num)) {
      if (!contains_obj(off_arr.Get(), dest_num)) {
        off_arr->AppendNew<CPDF_Reference>(dest, dest_num);
      }
    } else if (!contains_obj(on_arr.Get(), dest_num)) {
      on_arr->AppendNew<CPDF_Reference>(dest, dest_num);
    }
  }
}

void ScrubAndRemapObjectTree(
    CPDF_Object* root_obj,
    CPDF_Document* dest,
    const std::map<uint32_t, uint32_t>& object_map,
    const std::map<uint32_t, uint32_t>& dedup_remap,
    std::set<const CPDF_Object*>* visited,
    bool strip_struct_parents) {
  if (!root_obj || !visited->insert(root_obj).second) {
    return;
  }
  if (CPDF_Stream* stream = root_obj->AsMutableStream()) {
    ScrubAndRemapObjectTree(stream->GetMutableDict().Get(), dest, object_map,
                            dedup_remap, visited, strip_struct_parents);
    return;
  }
  if (CPDF_Array* arr = root_obj->AsMutableArray()) {
    for (size_t i = 0; i < arr->size(); ++i) {
      RetainPtr<CPDF_Object> item = arr->GetMutableObjectAt(i);
      if (!item) {
        continue;
      }
      if (CPDF_Reference* ref = item->AsMutableReference()) {
        RetainPtr<const CPDF_Object> ref_direct = ref->GetDirect();
        if (!ref_direct) {
          arr->SetNewAt<CPDF_Null>(i);
          continue;
        }
        const bool already_in_dest =
            ref_direct.Get() ==
            dest->GetOrParseIndirectObject(ref->GetRefObjNum()).Get();
        if (!already_in_dest) {
          auto it = object_map.find(ref->GetRefObjNum());
          if (it != object_map.end()) {
            uint32_t target = it->second;
            if (auto dit = dedup_remap.find(target); dit != dedup_remap.end()) {
              target = dit->second;
            }
            ref->SetRef(dest, target);
          } else {
            arr->SetNewAt<CPDF_Null>(i);
          }
        } else if (auto dit = dedup_remap.find(ref->GetRefObjNum());
                   dit != dedup_remap.end()) {
          ref->SetRef(dest, dit->second);
        }
      } else {
        ScrubAndRemapObjectTree(item.Get(), dest, object_map, dedup_remap,
                                visited, false);
      }
    }
    return;
  }
  if (CPDF_Dictionary* dict = root_obj->AsMutableDictionary()) {
    if (strip_struct_parents) {
      dict->RemoveFor("StructParents");
      dict->RemoveFor("StructParent");
    }
    std::vector<ByteString> remove_keys;
    std::vector<std::pair<ByteString, uint32_t>> retarget_refs;
    std::vector<RetainPtr<CPDF_Object>> nested_objs;
    {
      CPDF_DictionaryLocker locker(dict);
      for (const auto& [k, v] : locker) {
        if (!v) {
          continue;
        }
        if (const CPDF_Reference* ref = v->AsReference()) {
          RetainPtr<const CPDF_Object> ref_direct = ref->GetDirect();
          if (!ref_direct) {
            remove_keys.push_back(k);
            continue;
          }
          const bool already_in_dest =
              ref_direct.Get() ==
              dest->GetOrParseIndirectObject(ref->GetRefObjNum()).Get();
          if (!already_in_dest) {
            auto it = object_map.find(ref->GetRefObjNum());
            if (it != object_map.end()) {
              uint32_t target = it->second;
              if (auto dit = dedup_remap.find(target);
                  dit != dedup_remap.end()) {
                target = dit->second;
              }
              retarget_refs.emplace_back(k, target);
            } else {
              remove_keys.push_back(k);
            }
          } else if (auto dit = dedup_remap.find(ref->GetRefObjNum());
                     dit != dedup_remap.end()) {
            retarget_refs.emplace_back(k, dit->second);
          }
        } else {
          nested_objs.push_back(v);
        }
      }
    }
    for (const ByteString& k : remove_keys) {
      dict->RemoveFor(k.AsStringView());
    }
    for (const auto& [k, target] : retarget_refs) {
      dict->SetNewFor<CPDF_Reference>(k, dest, target);
    }
    for (const RetainPtr<CPDF_Object>& nested : nested_objs) {
      ScrubAndRemapObjectTree(nested.Get(), dest, object_map, dedup_remap,
                              visited, strip_struct_parents);
    }
  }
}

}  // namespace

FPDF_EXPORT void FPDF_CALLCONV
EPDFBaidu_DocumentSetContentCowMode(FPDF_DOCUMENT document, FPDF_BOOL enabled) {
  CPDF_Document* doc = CPDFDocumentFromFPDFDocument(document);
  if (doc) {
    doc->SetContentCowMode(enabled != 0);
  }
}

FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_PageGenerateContentCow(FPDF_DOCUMENT document, FPDF_PAGE page) {
  CPDF_Document* doc = CPDFDocumentFromFPDFDocument(document);
  if (!doc || !page) {
    return 0;
  }
  const bool prev = doc->IsContentCowMode();
  doc->SetContentCowMode(true);
  const FPDF_BOOL ok = FPDFPage_GenerateContent(page);
  doc->SetContentCowMode(prev);
  return ok;
}

namespace {

// Streams above this size are matched only by a shared view, never by
// reading and hashing their bytes: duplicating a large image costs no I/O
// when it is the same view, and hashing gigabytes to find a match elsewhere
// would cost more than the bytes it saves.
constexpr size_t kContentDedupMaxBytes = 16 * 1024 * 1024;

// Resident stream objects of |doc| (parsed already, nothing parsed here): a
// layer's own objects and the objects its base has cached. Each is reported
// as the layer resolves it.
void ForEachResidentStream(
    CPDF_Document* doc,
    uint32_t max_objnum,
    const std::function<void(uint32_t, const CPDF_Stream*)>& visit) {
  std::set<uint32_t> seen;
  auto report = [&](uint32_t objnum) {
    if (objnum == 0 || objnum > max_objnum || !seen.insert(objnum).second) {
      return;
    }
    RetainPtr<const CPDF_Object> obj = doc->GetIndirectObject(objnum);
    if (const CPDF_Stream* stream = obj ? obj->AsStream() : nullptr) {
      visit(objnum, stream);
    }
  };
  for (const auto& [objnum, obj] : *doc) {
    report(objnum);
  }
  if (CPDF_LayerDocument* layer = CPDF_LayerDocument::FromDocument(doc)) {
    if (CPDF_BaseDocument* base = layer->GetBaseDocument()) {
      for (const auto& [objnum, obj] : *base) {
        report(objnum);
      }
    }
  }
}

// Deduplicates immutable streams among |candidate_objs| (new in |dest|)
// against each other and against streams |dest| already holds in memory,
// filling |dedup_remap| (duplicate -> kept). Matching is by shared view
// first (no I/O), then by content hash for streams up to
// kContentDedupMaxBytes whose header and size match another stream's.
void FindDuplicateStreams(CPDF_Document* dest,
                          uint32_t max_obj_before,
                          const std::vector<uint32_t>& candidate_objs,
                          std::map<uint32_t, uint32_t>* dedup_remap) {
  struct Candidate {
    uint32_t objnum;
    RetainPtr<const CPDF_Stream> stream;
    ByteString header;
  };
  std::vector<Candidate> candidates;
  std::set<ByteString> candidate_headers;
  for (uint32_t obj_num : candidate_objs) {
    RetainPtr<const CPDF_Object> obj = dest->GetIndirectObject(obj_num);
    const CPDF_Stream* stream = obj ? obj->AsStream() : nullptr;
    if (!IsImmutableDeduplicableStream(stream)) {
      continue;
    }
    ByteString header = StreamHeaderKey(stream);
    if (header.IsEmpty()) {
      continue;
    }
    candidate_headers.insert(header);
    candidates.push_back({obj_num, pdfium::WrapRetain(stream), header});
  }
  if (candidates.empty()) {
    return;
  }

  // Index the resident streams of |dest| whose header matches a candidate.
  std::map<std::pair<const IFX_SeekableReadStream*, ByteString>, uint32_t>
      by_view;
  std::map<ByteString, std::vector<std::pair<uint32_t, RetainPtr<const CPDF_Stream>>>>
      by_header;
  ForEachResidentStream(
      dest, max_obj_before, [&](uint32_t objnum, const CPDF_Stream* stream) {
        if (!IsImmutableDeduplicableStream(stream)) {
          return;
        }
        ByteString header = StreamHeaderKey(stream);
        if (!candidate_headers.contains(header)) {
          return;
        }
        if (const IFX_SeekableReadStream* view = SharedViewOf(stream)) {
          by_view.try_emplace({view, header}, objnum);
        }
        by_header[header].emplace_back(objnum, pdfium::WrapRetain(stream));
      });
  std::map<ByteString, size_t> header_counts;
  for (const auto& [header, members] : by_header) {
    header_counts[header] += members.size();
  }
  for (const Candidate& candidate : candidates) {
    ++header_counts[candidate.header];
  }

  std::map<ByteString, uint32_t> by_content;
  std::set<ByteString> hashed_headers;
  auto hash_dest_header = [&](const ByteString& header) {
    if (!hashed_headers.insert(header).second) {
      return;
    }
    auto it = by_header.find(header);
    if (it == by_header.end()) {
      return;
    }
    for (const auto& [objnum, stream] : it->second) {
      if (stream->GetRawSize() > kContentDedupMaxBytes) {
        continue;
      }
      const ByteString fp = ComputeStreamFingerprint(stream.Get(), header);
      if (!fp.IsEmpty()) {
        by_content.try_emplace(fp, objnum);
      }
    }
  };

  for (const Candidate& candidate : candidates) {
    if (const IFX_SeekableReadStream* view = SharedViewOf(candidate.stream.Get())) {
      auto [it, inserted] =
          by_view.try_emplace({view, candidate.header}, candidate.objnum);
      if (!inserted && it->second != candidate.objnum) {
        (*dedup_remap)[candidate.objnum] = it->second;
        continue;
      }
    }
    if (header_counts[candidate.header] < 2 ||
        candidate.stream->GetRawSize() > kContentDedupMaxBytes) {
      continue;
    }
    hash_dest_header(candidate.header);
    const ByteString fp =
        ComputeStreamFingerprint(candidate.stream.Get(), candidate.header);
    if (fp.IsEmpty()) {
      continue;
    }
    auto [it, inserted] = by_content.try_emplace(fp, candidate.objnum);
    if (!inserted && it->second != candidate.objnum) {
      (*dedup_remap)[candidate.objnum] = it->second;
    }
  }
}

// Objects new in |dest| since |max_obj_before|, plus the copied pages that
// took chosen numbers at or below it.
std::vector<uint32_t> NewObjectsOf(CPDF_Document* dest,
                                   uint32_t max_obj_before,
                                   const std::map<uint32_t, uint32_t>& page_map) {
  std::vector<uint32_t> objs;
  const uint32_t max_obj_after = dest->GetLastObjNum();
  for (uint32_t obj_num = max_obj_before + 1; obj_num <= max_obj_after;
       ++obj_num) {
    objs.push_back(obj_num);
  }
  for (const auto& [src_num, dest_num] : page_map) {
    if (dest_num <= max_obj_before) {
      objs.push_back(dest_num);
    }
  }
  return objs;
}

// Copies |src|'s pages into |dest| sharing stream views, then carries over
// the outlines, named destinations and optional content that target them.
// Fills |object_map| and |page_map|; returns false when the import fails.
bool ImportPagesSharing(CPDF_Document* dest,
                        CPDF_Document* src,
                        const int* page_indices,
                        unsigned long length,
                        int index,
                        const uint32_t* page_objnums,
                        std::map<uint32_t, uint32_t>* object_map,
                        std::map<uint32_t, uint32_t>* page_map) {
  if (!epdf::ImportPagesWithMap(dest, src, page_indices, length, index,
                                page_objnums, object_map,
                                /*share_stream_storage=*/true)) {
    return false;
  }
  // Open a view over src for reading /Outlines, /Dests, /OCProperties, while
  // dest writes directly into its open transaction / document.
  CPDF_DocumentViewScope src_view(src);
  for (const auto& [src_num, dest_num] : *object_map) {
    RetainPtr<const CPDF_Object> obj = dest->GetOrParseIndirectObject(dest_num);
    const CPDF_Dictionary* dict = obj ? obj->AsDictionary() : nullptr;
    if (dict && dict->GetNameFor("Type") == "Page") {
      (*page_map)[src_num] = dest_num;
    }
  }
  MigrateNamedDests(src, dest, *page_map);
  MigrateOutlines(src, dest, *page_map);
  MigrateOCProperties(src, dest, *object_map);
  return true;
}

// Scrub any cross-document CPDF_References (UnownedPtr to src) and rewrite
// references to deduplicated streams.
void ScrubImported(CPDF_Document* dest,
                   const std::vector<uint32_t>& candidate_objs,
                   const std::map<uint32_t, uint32_t>& object_map,
                   const std::map<uint32_t, uint32_t>& dedup_remap) {
  std::set<const CPDF_Object*> visited;
  for (uint32_t obj_num : candidate_objs) {
    if (dedup_remap.contains(obj_num)) {
      continue;
    }
    RetainPtr<CPDF_Object> mutable_obj = dest->GetMutableIndirectObject(obj_num);
    if (mutable_obj) {
      ScrubAndRemapObjectTree(mutable_obj.Get(), dest, object_map, dedup_remap,
                              &visited, /*strip_struct_parents=*/true);
    }
  }
  if (RetainPtr<CPDF_Dictionary> root = dest->GetMutableRoot()) {
    ScrubAndRemapObjectTree(root.Get(), dest, object_map, dedup_remap, &visited,
                            /*strip_struct_parents=*/false);
  }
  for (const auto& [dup_num, kept_num] : dedup_remap) {
    dest->DeleteIndirectObject(dup_num);
  }
}

}  // namespace

FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_ImportPagesDetached(FPDF_DOCUMENT dest_doc,
                              FPDF_DOCUMENT src_doc,
                              const int* page_indices,
                              unsigned long length,
                              int index,
                              const uint32_t* page_objnums) {
  CPDF_Document* dest = CPDFDocumentFromFPDFDocument(dest_doc);
  CPDF_Document* src = CPDFDocumentFromFPDFDocument(src_doc);
  if (!dest || !src || dest == src || (page_indices && length == 0)) {
    return 0;
  }

  const uint32_t max_obj_before = dest->GetLastObjNum();
  std::map<uint32_t, uint32_t> object_map;
  std::map<uint32_t, uint32_t> page_map;
  if (!ImportPagesSharing(dest, src, page_indices, length, index, page_objnums,
                          &object_map, &page_map)) {
    return 0;
  }
  const std::vector<uint32_t> candidate_objs =
      NewObjectsOf(dest, max_obj_before, page_map);

  // Copies share their source's self-contained views (a file the view opened
  // itself, or bytes it owns), which stay valid after |src| closes. A view
  // over the caller's callbacks does not, so its bytes are copied now. A
  // shared unfiltered stream is written as it is, chunk by chunk, instead of
  // being loaded whole and compressed on save.
  for (uint32_t obj_num : candidate_objs) {
    RetainPtr<CPDF_Object> mutable_obj = dest->GetMutableIndirectObject(obj_num);
    CPDF_Stream* stream = mutable_obj ? mutable_obj->AsMutableStream() : nullptr;
    if (!stream || stream->IsMemoryBased()) {
      continue;
    }
    RetainPtr<IFX_SeekableReadStream> view = stream->BackingView();
    if (!view || !view->IsSelfContained()) {
      stream->TakeData(stream->ReadAllRawData());
    } else if (!stream->HasFilter()) {
      stream->set_passthrough_unfiltered(true);
    }
  }

  std::map<uint32_t, uint32_t> dedup_remap;
  FindDuplicateStreams(dest, max_obj_before, candidate_objs, &dedup_remap);
  ScrubImported(dest, candidate_objs, object_map, dedup_remap);
  return 1;
}

FPDF_EXPORT void* FPDF_CALLCONV
EPDFBaidu_CreateBlankPdfWithPage(double width,
                                 double height,
                                 unsigned long* out_size) {
  if (out_size) {
    *out_size = 0;
  }
  if (!out_size || !std::isfinite(width) || !std::isfinite(height) ||
      width <= 0.0 || height <= 0.0) {
    return nullptr;
  }
  FPDF_DOCUMENT doc = FPDF_CreateNewDocument();
  if (!doc) {
    return nullptr;
  }
  if (CPDF_Document* cpdf_doc = CPDFDocumentFromFPDFDocument(doc)) {
    cpdf_doc->DropCreatedDocumentInfo();
  }
  FPDF_PAGE page = FPDFPage_New(doc, 0, width, height);
  if (!page) {
    FPDF_CloseDocument(doc);
    return nullptr;
  }
  FPDF_ClosePage(page);
  void* buf =
      EPDF_SaveDocumentToOwnedBuffer(doc, FPDF_NO_INCREMENTAL, out_size);
  FPDF_CloseDocument(doc);
  return buf;
}
