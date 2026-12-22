// Copyright 2014 The PDFium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Original code copyright 2014 Foxit Software Inc. http://www.foxitsoftware.com

#include "core/fpdfapi/edit/cpdf_creator.h"

#include <stdint.h>

#include <inttypes.h>
#include <algorithm>
#include <array>
#include <deque>
#include <limits>
#include <map>
#include <set>
#include <utility>
#include <vector>

#include "core/fpdfapi/edit/cpdf_fontsubsetter.h"
#include "core/fpdfapi/edit/cpdf_save_object_reader.h"
#include "core/fpdfapi/edit/cpdf_save_trailer.h"
#include "core/fpdfapi/parser/cpdf_array.h"
#include "core/fpdfapi/parser/cpdf_cross_ref_table.h"
#include "core/fpdfapi/parser/cpdf_crypto_handler.h"
#include "core/fpdfapi/parser/cpdf_dictionary.h"
#include "core/fpdfapi/parser/cpdf_document.h"
#include "core/fpdfapi/parser/cpdf_document_view_scope.h"
#include "core/fpdfapi/parser/cpdf_encryptor.h"
#include "core/fpdfapi/parser/cpdf_flateencoder.h"
#include "core/fpdfapi/parser/cpdf_layer_document.h"
#include "core/fpdfapi/parser/cpdf_number.h"
#include "core/fpdfapi/parser/cpdf_object_equality.h"
#include "core/fpdfapi/parser/cpdf_object_walker.h"
#include "core/fpdfapi/parser/cpdf_parser.h"
#include "core/fpdfapi/parser/cpdf_reference.h"
#include "core/fpdfapi/parser/cpdf_security_handler.h"
#include "core/fpdfapi/parser/cpdf_string.h"
#include "core/fpdfapi/parser/fpdf_parser_utility.h"
#include "core/fxcrt/check.h"
#include "core/fxcrt/check_op.h"
#include "core/fxcrt/containers/contains.h"
#include "core/fxcrt/epdf_secure_random.h"
#include "core/fxcrt/fixed_size_data_vector.h"
#include "core/fxcrt/fx_extension.h"
#include "core/fxcrt/fx_safe_types.h"
#include "core/fxcrt/mask.h"
#include "core/fxcrt/raw_span.h"
#include "core/fxcrt/span_util.h"
#include "core/fxcrt/stl_util.h"

namespace {

const size_t kArchiveBufferSize = 32768;

// EmbedPDF(layer-save): the append-only and skip-if-unchanged layer saves.
constexpr Mask<CPDF_Creator::CreateFlags> kAllValidFlags{
    CPDF_Creator::CreateFlags::kIncremental,
    CPDF_Creator::CreateFlags::kNoOriginal,
    CPDF_Creator::CreateFlags::kRemoveSecurity,
    CPDF_Creator::CreateFlags::kSubsetNewFonts,
    CPDF_Creator::CreateFlags::kIncrementalAppendOnly,
    CPDF_Creator::CreateFlags::kSkipIfUnchangedSinceLoad};
constexpr Mask<CPDF_Creator::CreateFlags> kConflictingFlags{
    CPDF_Creator::CreateFlags::kIncremental,
    CPDF_Creator::CreateFlags::kNoOriginal};
// EmbedPDF(layer-save): the largest offset a cross-reference entry can hold.
// EmbedPDF(baidu-large-file-64bit): 32-bit targets keep 0xffffffff; 64-bit
// targets support 10-digit xref tables up to 9,999,999,999 bytes and XRef
// streams beyond that.
constexpr FX_FILESIZE kMaxFourByteXrefOffset = 0xffffffff;
// EmbedPDF(baidu-large-file-64bit): signed 32-bit /Prev limit in upstream
// PDFium-based viewers (e.g. Chromium PDF viewer).
constexpr FX_FILESIZE kMaxSigned32BitXrefOffset = 0x7fffffff;
#if defined(ARCH_CPU_64_BITS)
constexpr FX_FILESIZE kMaxTenDigitXrefOffset = 9999999999LL;
#endif

class FileBufferArchive final : public IFX_ArchiveStream {
 public:
  explicit FileBufferArchive(RetainPtr<IFX_RetainableWriteStream> file);
  ~FileBufferArchive() override;

  bool WriteBlock(pdfium::span<const uint8_t> buffer) override;
  FX_FILESIZE CurrentOffset() const override { return offset_; }
  // EmbedPDF(layer-save): an append-only delta's offsets count from the end of
  // what it is appended to.
  void SetNotionalStartOffset(FX_FILESIZE offset) { offset_ = offset; }

 private:
  bool Flush();

  FX_FILESIZE offset_ = 0;
  FixedSizeDataVector<uint8_t> buffer_;
  pdfium::raw_span<uint8_t> available_;
  RetainPtr<IFX_RetainableWriteStream> const backing_file_;
};

FileBufferArchive::FileBufferArchive(RetainPtr<IFX_RetainableWriteStream> file)
    : buffer_(FixedSizeDataVector<uint8_t>::Uninit(kArchiveBufferSize)),
      available_(buffer_.span()),
      backing_file_(std::move(file)) {
  DCHECK(backing_file_);
}

FileBufferArchive::~FileBufferArchive() {
  Flush();
}

bool FileBufferArchive::Flush() {
  size_t used = buffer_.size() - available_.size();
  available_ = buffer_.span();
  return used == 0 || backing_file_->WriteBlock(available_.first(used));
}

bool FileBufferArchive::WriteBlock(pdfium::span<const uint8_t> buffer) {
  if (buffer.empty()) {
    return true;
  }

  pdfium::span<const uint8_t> src_span = buffer;
  while (!src_span.empty()) {
    size_t copy_size = std::min(available_.size(), src_span.size());
    available_ = fxcrt::spancpy(available_, src_span.first(copy_size));
    src_span = src_span.subspan(copy_size);
    if (available_.empty() && !Flush()) {
      return false;
    }
  }

  FX_SAFE_FILESIZE safe_offset = offset_;
  safe_offset += buffer.size();
  if (!safe_offset.IsValid()) {
    return false;
  }

  offset_ = safe_offset.ValueOrDie();
  return true;
}

// EmbedPDF(save-generations): a cross-reference stream entry carries its
// object's generation, in two bytes.
bool OutputIndex(IFX_ArchiveStream* archive,
                 FX_FILESIZE offset,
                 uint32_t generation) {
  return archive->WriteByte(static_cast<uint8_t>(offset >> 24)) &&
         archive->WriteByte(static_cast<uint8_t>(offset >> 16)) &&
         archive->WriteByte(static_cast<uint8_t>(offset >> 8)) &&
         archive->WriteByte(static_cast<uint8_t>(offset)) &&
         archive->WriteByte(static_cast<uint8_t>(generation >> 8)) &&
         archive->WriteByte(static_cast<uint8_t>(generation));
}

// EmbedPDF(baidu-large-file-64bit): 1-byte type + 4-byte field2 + 2-byte
// field3 for cumulative /W[1 4 2] XRef streams in (2 GiB, 4 GiB].
bool OutputFullIndex32(IFX_ArchiveStream* archive,
                       uint8_t type,
                       uint32_t field2,
                       uint32_t field3) {
  return archive->WriteByte(type) &&
         archive->WriteByte(static_cast<uint8_t>(field2 >> 24)) &&
         archive->WriteByte(static_cast<uint8_t>(field2 >> 16)) &&
         archive->WriteByte(static_cast<uint8_t>(field2 >> 8)) &&
         archive->WriteByte(static_cast<uint8_t>(field2)) &&
         archive->WriteByte(static_cast<uint8_t>(field3 >> 8)) &&
         archive->WriteByte(static_cast<uint8_t>(field3));
}

// EmbedPDF(baidu-large-file-64bit): true when any base xref section offset
// exceeds INT32_MAX.
bool HasXRefSectionAboveSigned32Bit(const CPDF_Parser* parser) {
  if (!parser) {
    return false;
  }
  if (parser->GetLastXRefOffset() > kMaxSigned32BitXrefOffset) {
    return true;
  }
  for (const auto& section : parser->GetCrossRefSections()) {
    if (section.offset > kMaxSigned32BitXrefOffset) {
      return true;
    }
  }
  return false;
}

#if defined(ARCH_CPU_64_BITS)
// EmbedPDF(baidu-large-file-64bit): 8-byte offset + 2-byte generation for
// /W[0 8 2] incremental XRef streams above 4 GiB.
bool OutputIndex64(IFX_ArchiveStream* archive,
                   FX_FILESIZE offset,
                   uint32_t generation) {
  const uint64_t uoffset = static_cast<uint64_t>(offset);
  return archive->WriteByte(static_cast<uint8_t>(uoffset >> 56)) &&
         archive->WriteByte(static_cast<uint8_t>(uoffset >> 48)) &&
         archive->WriteByte(static_cast<uint8_t>(uoffset >> 40)) &&
         archive->WriteByte(static_cast<uint8_t>(uoffset >> 32)) &&
         archive->WriteByte(static_cast<uint8_t>(uoffset >> 24)) &&
         archive->WriteByte(static_cast<uint8_t>(uoffset >> 16)) &&
         archive->WriteByte(static_cast<uint8_t>(uoffset >> 8)) &&
         archive->WriteByte(static_cast<uint8_t>(uoffset)) &&
         archive->WriteByte(static_cast<uint8_t>(generation >> 8)) &&
         archive->WriteByte(static_cast<uint8_t>(generation));
}

// EmbedPDF(baidu-large-file-64bit): 1-byte type + 8-byte field2 + 2-byte
// generation for full /W[1 8 2] 64-bit XRef streams above 9.31 GiB.
bool OutputFullIndex64(IFX_ArchiveStream* archive,
                       uint8_t type,
                       uint64_t field2,
                       uint32_t generation) {
  return archive->WriteByte(type) &&
         archive->WriteByte(static_cast<uint8_t>(field2 >> 56)) &&
         archive->WriteByte(static_cast<uint8_t>(field2 >> 48)) &&
         archive->WriteByte(static_cast<uint8_t>(field2 >> 40)) &&
         archive->WriteByte(static_cast<uint8_t>(field2 >> 32)) &&
         archive->WriteByte(static_cast<uint8_t>(field2 >> 24)) &&
         archive->WriteByte(static_cast<uint8_t>(field2 >> 16)) &&
         archive->WriteByte(static_cast<uint8_t>(field2 >> 8)) &&
         archive->WriteByte(static_cast<uint8_t>(field2)) &&
         archive->WriteByte(static_cast<uint8_t>(generation >> 8)) &&
         archive->WriteByte(static_cast<uint8_t>(generation));
}
#endif

// EmbedPDF(layer-save): a 64-bit offset in ten digits; upstream formatted it
// with %d. An append-only delta's offsets start where its base ends.
ByteString FormatXrefOffset10(FX_FILESIZE offset) {
  return ByteString::Format("%010" PRId64, static_cast<int64_t>(offset));
}

// EmbedPDF(save-generations): the generations the input file, or a layer's
// loaded delta, gives its objects.
class InputWriteContext final : public CPDF_WriteContext {
 public:
  explicit InputWriteContext(const CPDF_Parser* parser,
                             const CPDF_LayerDocument* layer = nullptr)
      : parser_(parser), layer_(layer) {}

  uint32_t GetObjectGeneration(uint32_t object_number) const override {
    if (layer_) {
      if (auto twin = layer_->FindLoadedDeltaTwin(object_number)) {
        return twin->GetGenNum();
      }
    }
    const auto* info =
        parser_->GetCrossRefTable()->GetObjectInfo(object_number);
    return info && info->type == CPDF_CrossRefTable::ObjectType::kNormal
               ? info->gennum
               : 0;
  }

 private:
  UnownedPtr<const CPDF_Parser> const parser_;
  UnownedPtr<const CPDF_LayerDocument> const layer_;
};

// EmbedPDF(save-traversal): the queue a save walks from its roots, one bit
// per visited object. Only numbered objects enter the work queue. Inline
// containers are visited within one object; primitive values need no
// persistent traversal state.
class SaveObjectWorklist {
 public:
  explicit SaveObjectWorklist(CPDF_SaveObjectReader* preferred_reader = nullptr)
      : preferred_reader_(preferred_reader) {}

  void Add(uint32_t object_number) {
    if (object_number == 0 || object_number == CPDF_Object::kInvalidObjNum) {
      return;
    }

    // Sparse bitmap pages avoid allocating by an untrusted maximum object
    // number, while keeping dense documents to one bit per object.
    constexpr uint32_t kObjectsPerPage = 4096;
    auto& page = visited_[object_number / kObjectsPerPage];
    const uint32_t index = object_number % kObjectsPerPage;
    uint64_t& word = page[index / 64];
    const uint64_t mask = uint64_t{1} << (index % 64);
    if ((word & mask) != 0) {
      return;
    }
    word |= mask;
    if (preferred_reader_ && preferred_reader_->IsCached(object_number)) {
      preferred_.push_back(object_number);
    } else {
      pending_.push_back(object_number);
    }
  }

  void AddReferences(RetainPtr<const CPDF_Object> object) {
    for (uint32_t number : CPDF_CollectReferences(std::move(object))) {
      Add(number);
    }
  }

  bool empty() const { return preferred_.empty() && pending_.empty(); }

  uint32_t TakeNext() {
    auto& queue = preferred_.empty() ? pending_ : preferred_;
    const uint32_t object_number = queue.front();
    queue.pop_front();
    return object_number;
  }

 private:
  std::map<uint32_t, std::array<uint64_t, 64>> visited_;
  UnownedPtr<CPDF_SaveObjectReader> const preferred_reader_;
  std::deque<uint32_t> preferred_;
  std::deque<uint32_t> pending_;
};

// EmbedPDF(save-security): a new half of /ID is 16 bytes from the secure
// random source. FX_Random follows from a 32-bit seed, so its bytes could be
// found again.
bool AppendNewIDHalf(CPDF_Array* id_array) {
  std::array<uint8_t, 16> half;
  if (!EPDF_FillSecureRandom(half)) {
    return false;
  }
  id_array->AppendNew<CPDF_String>(pdfium::as_byte_span(half),
                                   CPDF_String::DataType::kIsHex);
  return true;
}

}  // namespace

CPDF_Creator::CPDF_Creator(CPDF_Document* doc,
                           RetainPtr<IFX_RetainableWriteStream> archive)
    : document_(doc),
      parser_(doc->GetParser()),
      encrypt_dict_(parser_ ? parser_->GetEncryptDict() : nullptr),
      security_handler_(parser_ ? parser_->GetSecurityHandler() : nullptr),
      last_obj_num_(document_->GetLastObjNum()),
      archive_(std::make_unique<FileBufferArchive>(std::move(archive))) {}

CPDF_Creator::~CPDF_Creator() = default;

// EmbedPDF(layer-save): FormatXrefOffset10() for tests.
// static
ByteString CPDF_Creator::FormatXrefOffset10ForTesting(FX_FILESIZE offset) {
  return FormatXrefOffset10(offset);
}

// EmbedPDF(baidu-large-file-64bit): allow 64-bit full-rewrite unit tests to
// start at > 9.31 GiB offsets without writing 10 GiB padding buffers.
void CPDF_Creator::SetNotionalStartOffsetForTesting(FX_FILESIZE offset) {
#if defined(ARCH_CPU_64_BITS)
  testing_start_offset_ = offset;
#else
  (void)offset;
#endif
}

// EmbedPDF(save-generations): an object keeps its generation, in its header,
// its encryption key and the references it writes.
bool CPDF_Creator::WriteIndirectObj(uint32_t objnum, const CPDF_Object* pObj) {
  const uint32_t generation = GetObjectGeneration(objnum);
  if (!archive_->WriteDWord(objnum) || !archive_->WriteString(" ") ||
      !archive_->WriteDWord(generation) || !archive_->WriteString(" obj\r\n")) {
    return false;
  }

  std::unique_ptr<CPDF_Encryptor> encryptor;
  // EmbedPDF(bug-fix): see IsClearMetadata().
  if (GetCryptoHandler() && pObj != encrypt_dict_ && !IsClearMetadata(objnum)) {
    encryptor = std::make_unique<CPDF_Encryptor>(GetCryptoHandler(), objnum,
                                                 generation);
  }

  if (!pObj->WriteTo(archive_.get(), encryptor.get(), this)) {
    return false;
  }

  return archive_->WriteString("\r\nendobj\r\n");
}

// EmbedPDF(bug-fix): the document's metadata stream stays in the clear when
// the encryption dictionary says /EncryptMetadata false, as the parser reads
// it. Every other stream is encrypted, other metadata streams included.
bool CPDF_Creator::IsClearMetadata(uint32_t objnum) const {
  if (!security_handler_ || security_handler_->IsMetadataEncrypted()) {
    return false;
  }
  const CPDF_Dictionary* root = document_->GetRoot();
  RetainPtr<const CPDF_Reference> metadata =
      root ? ToReference(root->GetObjectFor("Metadata")) : nullptr;
  return metadata && metadata->GetRefObjNum() == objnum;
}

// EmbedPDF(save-generations): the generation an incremental save writes for an
// object: the layer's version's, or the input file's. A full save writes 0.
uint32_t CPDF_Creator::GetObjectGeneration(uint32_t object_number) const {
  if (!is_incremental_) {
    return 0;
  }

  // A loaded layer delta may carry an identity newer than the base's xref.
  // This lookup is cache-only and never promotes or parses an object.
  if (auto local = document_->FindPromotedObject(object_number)) {
    return local->GetGenNum();
  }
  if (parser_) {
    return InputWriteContext(parser_).GetObjectGeneration(object_number);
  }
  // New objects and objects originally stored in object streams use zero.
  return 0;
}

// EmbedPDF(save-generations): a trailer reference with its target's
// generation.
bool CPDF_Creator::WriteReference(uint32_t object_number) {
  return archive_->WriteString(" ") && archive_->WriteDWord(object_number) &&
         archive_->WriteString(" ") &&
         archive_->WriteDWord(GetObjectGeneration(object_number)) &&
         archive_->WriteString(" R");
}

// EmbedPDF(save-traversal): a full save walks the live objects from the
// trailer's roots and reads them through CPDF_SaveObjectReader, without filling
// the document's caches. Replaces WriteOldIndirectObject() and WriteOldObjs().
bool CPDF_Creator::WriteFullDocument() {
  CPDF_DocumentViewScope view(document_);
  CPDF_SaveObjectReader reader(document_);
  SaveObjectWorklist pending;

  // Upstream subsets new fonts in WriteNewObjs(), which a full save doesn't
  // run.
  std::map<uint32_t, RetainPtr<const CPDF_Object>> font_obj_overrides;
  if (subset_new_fonts_) {
    CPDF_FontSubsetter subsetter(document_);
    font_obj_overrides = subsetter.GenerateObjectOverrides(NewObjectNumbers());
  }

  for (uint32_t number : trailer_->roots()) {
    pending.Add(number);
  }

  while (!pending.empty()) {
    const uint32_t object_number = pending.TakeNext();
    RetainPtr<const CPDF_Object> object = reader.Read(object_number);
    if (!object) {
      // Match the existing writer's treatment of unresolved references.
      continue;
    }
    if (auto it = font_obj_overrides.find(object_number);
        it != font_obj_overrides.end()) {
      object = it->second;
    }

    pending.AddReferences(object);
    object_offsets_[object_number] = archive_->CurrentOffset();
    if (!WriteIndirectObj(object_number, object.Get())) {
      return false;
    }
  }

  if (!object_offsets_.empty()) {
    last_obj_num_ = object_offsets_.rbegin()->first;
  }

  return true;
}

std::vector<uint32_t> CPDF_Creator::NewObjectNumbers() const {
  std::vector<uint32_t> numbers;
  for (const auto& [object_number, object] : *document_) {
    if (object->GetObjNum() == CPDF_Object::kInvalidObjNum) {
      continue;
    }
    if (parser_ && parser_->IsValidObjectNumber(object_number) &&
        !parser_->IsObjectFree(object_number)) {
      continue;
    }
    numbers.push_back(object_number);
  }
  return numbers;
}

// EmbedPDF(view-scope, layer-save): objects are read as the layer sees them,
// and the cross-reference lists only the ones written.
bool CPDF_Creator::WriteNewObjs() {
  CPDF_DocumentViewScope view(document_);
  std::map<uint32_t, RetainPtr<const CPDF_Object>> font_obj_overrides;
  if (subset_new_fonts_) {
    CPDF_FontSubsetter subsetter(document_);
    font_obj_overrides = subsetter.GenerateObjectOverrides(new_obj_num_array_);
  }
  std::vector<uint32_t> written_new_obj_nums;
  for (size_t i = cur_obj_num_; i < new_obj_num_array_.size(); ++i) {
    uint32_t objnum = new_obj_num_array_[i];
    RetainPtr<const CPDF_Object> obj = document_->GetIndirectObject(objnum);
    if (!obj) {
      continue;
    }

    object_offsets_[objnum] = archive_->CurrentOffset();

    auto it = font_obj_overrides.find(objnum);
    const CPDF_Object* obj_to_write =
        it != font_obj_overrides.end() ? it->second.Get() : obj.Get();
    if (!WriteIndirectObj(objnum, obj_to_write)) {
      return false;
    }
    written_new_obj_nums.push_back(objnum);
  }
  new_obj_num_array_ = std::move(written_new_obj_nums);
  return true;
}

// EmbedPDF(layer-save): refuse an offset a cross-reference entry can't hold;
// an append-only delta's offsets start where its base ends.
bool CPDF_Creator::CheckEmittedOffset(FX_FILESIZE offset) {
  // EmbedPDF(baidu-large-file-64bit): allow > 4 GiB offsets on 64-bit targets.
#if defined(ARCH_CPU_64_BITS)
  // entries up to 9,999,999,999 bytes and unbounded offsets in XRef streams.
  if (offset < 0) {
    failure_reason_ = FailureReason::kAppendOnlyOffsetTooLarge;
    return false;
  }
  const bool using_xref_stream =
      force_64bit_xref_stream_ ||
      (is_incremental_ && parser_ && parser_->IsXRefStream() &&
       !flatten_xref_stream_to_ascii_);
  if (using_xref_stream || offset <= kMaxTenDigitXrefOffset) {
    return true;
  }
  failure_reason_ = FailureReason::kAppendOnlyOffsetTooLarge;
  return false;
#else
  // EmbedPDF(baidu-large-file-64bit): preserve 4 GiB cap on 32-bit targets.
  if (offset <= kMaxFourByteXrefOffset) {
    return true;
  }
  failure_reason_ = FailureReason::kAppendOnlyOffsetTooLarge;
  return false;
#endif
}

// EmbedPDF(baidu-large-file-64bit): detect existing or candidate digital
// signatures reachable from /Root's /Perms or /AcroForm /Fields without
// holding raw pointers across CPDF_SaveObjectReader::Read() calls.
bool IsSignedSignatureDict(const CPDF_Dictionary* dict) {
  return dict && dict->KeyExist("ByteRange") && dict->KeyExist("Contents");
}

bool HasSignedSignatureFromRoot(CPDF_Document* document,
                                CPDF_SaveObjectReader::Version version,
                                uint32_t root_objnum) {
  if (!document || root_objnum == 0 ||
      root_objnum == CPDF_Object::kInvalidObjNum) {
    return false;
  }

  constexpr size_t kMaxVisitedObjects = 65536;
  constexpr int kMaxInlineDepth = 16;

  CPDF_SaveObjectReader reader(document, version);
  std::deque<uint32_t> perms_queue;
  std::deque<uint32_t> field_node_queue;
  std::deque<uint32_t> value_obj_queue;
  std::set<uint32_t> visited_nodes;
  std::set<uint32_t> visited_values;

  auto enqueue_node = [&](uint32_t objnum) {
    if (objnum != 0 && objnum != CPDF_Object::kInvalidObjNum &&
        visited_nodes.size() < kMaxVisitedObjects &&
        visited_nodes.insert(objnum).second) {
      field_node_queue.push_back(objnum);
    }
  };
  auto enqueue_value = [&](uint32_t objnum) {
    if (objnum != 0 && objnum != CPDF_Object::kInvalidObjNum &&
        visited_values.size() < kMaxVisitedObjects &&
        visited_values.insert(objnum).second) {
      value_obj_queue.push_back(objnum);
    }
  };

  auto inspect_perms_dict = [&](const CPDF_Dictionary* perms_dict) -> bool {
    if (!perms_dict) {
      return false;
    }
    CPDF_DictionaryLocker locker(perms_dict);
    for (const auto& [key, val] : locker) {
      (void)key;
      if (!val) {
        continue;
      }
      if (const CPDF_Reference* ref = val->AsReference()) {
        enqueue_value(ref->GetRefObjNum());
      } else if (IsSignedSignatureDict(val->AsDictionary())) {
        return true;
      }
    }
    return false;
  };

  auto inspect_inline_node = [&](auto&& self, const CPDF_Object* obj,
                                 int depth) -> bool {
    if (!obj || depth > kMaxInlineDepth) {
      return false;
    }
    if (const CPDF_Reference* ref = obj->AsReference()) {
      enqueue_node(ref->GetRefObjNum());
      return false;
    }
    if (const CPDF_Array* arr = obj->AsArray()) {
      for (size_t i = 0; i < arr->size(); ++i) {
        if (self(self, arr->GetObjectAt(i).Get(), depth + 1)) {
          return true;
        }
      }
      return false;
    }
    const CPDF_Dictionary* dict = obj->AsDictionary();
    if (!dict) {
      return false;
    }
    if (RetainPtr<const CPDF_Object> v = dict->GetObjectFor("V")) {
      if (const CPDF_Reference* v_ref = v->AsReference()) {
        enqueue_value(v_ref->GetRefObjNum());
      } else if (IsSignedSignatureDict(v->AsDictionary())) {
        return true;
      }
    }
    if (RetainPtr<const CPDF_Object> fields = dict->GetObjectFor("Fields")) {
      if (self(self, fields.Get(), depth + 1)) {
        return true;
      }
    }
    if (RetainPtr<const CPDF_Object> kids = dict->GetObjectFor("Kids")) {
      if (self(self, kids.Get(), depth + 1)) {
        return true;
      }
    }
    return false;
  };

  {
    RetainPtr<const CPDF_Object> root = reader.Read(root_objnum);
    const CPDF_Dictionary* root_dict = root ? root->AsDictionary() : nullptr;
    if (!root_dict) {
      return false;
    }
    if (RetainPtr<const CPDF_Object> perms = root_dict->GetObjectFor("Perms")) {
      if (const CPDF_Reference* perms_ref = perms->AsReference()) {
        perms_queue.push_back(perms_ref->GetRefObjNum());
      } else if (inspect_perms_dict(perms->AsDictionary())) {
        return true;
      }
    }
    if (RetainPtr<const CPDF_Object> acro =
            root_dict->GetObjectFor("AcroForm")) {
      if (const CPDF_Reference* acro_ref = acro->AsReference()) {
        enqueue_node(acro_ref->GetRefObjNum());
      } else if (const CPDF_Dictionary* acro_dict = acro->AsDictionary()) {
        if (RetainPtr<const CPDF_Object> fields =
                acro_dict->GetObjectFor("Fields")) {
          if (inspect_inline_node(inspect_inline_node, fields.Get(), 0)) {
            return true;
          }
        }
      }
    }
  }

  while (!perms_queue.empty()) {
    const uint32_t perms_objnum = perms_queue.front();
    perms_queue.pop_front();
    RetainPtr<const CPDF_Object> perms_obj = reader.Read(perms_objnum);
    if (perms_obj && inspect_perms_dict(perms_obj->AsDictionary())) {
      return true;
    }
  }

  while (!field_node_queue.empty()) {
    const uint32_t node_objnum = field_node_queue.front();
    field_node_queue.pop_front();
    RetainPtr<const CPDF_Object> node_obj = reader.Read(node_objnum);
    if (inspect_inline_node(inspect_inline_node, node_obj.Get(), 0)) {
      return true;
    }
  }

  while (!value_obj_queue.empty()) {
    const uint32_t val_objnum = value_obj_queue.front();
    value_obj_queue.pop_front();
    RetainPtr<const CPDF_Object> val_obj = reader.Read(val_objnum);
    if (val_obj && IsSignedSignatureDict(val_obj->AsDictionary())) {
      return true;
    }
  }
  return false;
}

// EmbedPDF(baidu-large-file-64bit): flatten classic ASCII incremental xref
// when the base chain crosses INT32_MAX so viewers that truncate /Prev to
// signed 32-bit still resolve untouched base objects from the final table.
bool CPDF_Creator::CanFlattenIncrementalAsciiXRef() const {
  if (!is_incremental_ || !parser_ || parser_->IsXRefStream() ||
      !HasXRefSectionAboveSigned32Bit(parser_.get())) {
    return false;
  }
  const CPDF_CrossRefTable* table = parser_->GetCrossRefTable();
  if (!table) {
    return false;
  }
  const uint32_t max_obj_num = std::max(last_obj_num_, parser_->GetLastObjNum());
  if (max_obj_num == std::numeric_limits<uint32_t>::max()) {
    return false;
  }
#if defined(ARCH_CPU_64_BITS)
  constexpr FX_FILESIZE kMaxAsciiOffset = kMaxTenDigitXrefOffset;
#else
  constexpr FX_FILESIZE kMaxAsciiOffset = kMaxFourByteXrefOffset;
#endif
  for (const auto& [objnum, info] : table->objects_info()) {
    if (pdfium::Contains(object_offsets_, objnum)) {
      continue;
    }
    if (info.type == CPDF_CrossRefTable::ObjectType::kCompressed) {
      return false;
    }
    if (info.type == CPDF_CrossRefTable::ObjectType::kNormal &&
        (info.pos < 0 || info.pos > kMaxAsciiOffset)) {
      return false;
    }
  }
  return true;
}

// EmbedPDF(baidu-large-file-64bit): check whether the base or edited document
// carries any signature dictionary so revision chains are never severed.
bool CPDF_Creator::HasExistingSignature() const {
  CPDF_DocumentViewScope view(document_);
  if (parser_ && HasSignedSignatureFromRoot(
                     document_.get(), CPDF_SaveObjectReader::Version::kOriginal,
                     parser_->GetRootObjNum())) {
    return true;
  }
  // EmbedPDF(baidu-large-file-64bit): CPDF_SaveTrailer::root_number() is 0 when
  // /Root is copied from the combined trailer, so read the effective root
  // object number directly from document_->GetRoot() first.
  const uint32_t effective_root =
      (document_ && document_->GetRoot())
          ? document_->GetRoot()->GetObjNum()
          : (trailer_ ? trailer_->root_number() : 0);
  if (effective_root &&
      HasSignedSignatureFromRoot(document_.get(),
                                 CPDF_SaveObjectReader::Version::kEffective,
                                 effective_root)) {
    return true;
  }
  return false;
}

#if defined(ARCH_CPU_64_BITS)
// EmbedPDF(baidu-large-file-64bit): flatten unsigned (4 GiB, 9.31 GiB]
// incremental XRef-stream saves to a self-contained cumulative 10-digit ASCII
// xref table without /Prev. Upstream 32-bit XRef-stream parsers truncate
// /W[0 8 2] offsets modulo 2^32, whereas their ASCII xref parser reads 10-digit
// offsets via 64-bit FXSYS_atoi64(). Any untouched ObjStm-compressed objects
// are materialized directly into the delta so no /Prev chain is needed.
CPDF_Creator::FlattenXRefStreamAsciiResult
CPDF_Creator::TryPrepareFlattenXRefStreamToAscii() {
  if (!is_incremental_ || !parser_ || !parser_->IsXRefStream() ||
      require_new_changing_id_ || force_64bit_xref_stream_) {
    return FlattenXRefStreamAsciiResult::kNotApplicable;
  }
  const FX_FILESIZE pre_xref_offset = archive_->CurrentOffset();
  if (pre_xref_offset < 0 || pre_xref_offset > kMaxTenDigitXrefOffset) {
    return FlattenXRefStreamAsciiResult::kNotApplicable;
  }
  bool exceeds_4gib = pre_xref_offset > kMaxFourByteXrefOffset;
  if (!exceeds_4gib) {
    for (const auto& [objnum, offset] : object_offsets_) {
      (void)objnum;
      if (offset > kMaxFourByteXrefOffset) {
        exceeds_4gib = true;
        break;
      }
    }
  }
  if (!exceeds_4gib) {
    return FlattenXRefStreamAsciiResult::kNotApplicable;
  }
  const CPDF_CrossRefTable* base_table = parser_->GetCrossRefTable();
  if (!base_table) {
    return FlattenXRefStreamAsciiResult::kNotApplicable;
  }
  const uint32_t max_obj_num = std::max(last_obj_num_, parser_->GetLastObjNum());
  if (max_obj_num == std::numeric_limits<uint32_t>::max()) {
    return FlattenXRefStreamAsciiResult::kNotApplicable;
  }
  std::vector<uint32_t> compressed_objnums;
  for (const auto& [objnum, info] : base_table->objects_info()) {
    if (pdfium::Contains(object_offsets_, objnum)) {
      continue;
    }
    if (info.type == CPDF_CrossRefTable::ObjectType::kNormal) {
      if (info.pos < 0 || info.pos > kMaxTenDigitXrefOffset) {
        return FlattenXRefStreamAsciiResult::kNotApplicable;
      }
    } else if (info.type == CPDF_CrossRefTable::ObjectType::kCompressed) {
      compressed_objnums.push_back(objnum);
    }
  }
  if (HasExistingSignature()) {
    return FlattenXRefStreamAsciiResult::kNotApplicable;
  }
  if (!compressed_objnums.empty()) {
    CPDF_DocumentViewScope view(document_);
    CPDF_SaveObjectReader effective_reader(document_);
    // Pass 1: validate every compressed base object before emitting bytes.
    for (uint32_t objnum : compressed_objnums) {
      if (!effective_reader.Read(objnum)) {
        return FlattenXRefStreamAsciiResult::kNotApplicable;
      }
    }
    // Pass 2: stream compressed objects out as standalone indirect objects.
    for (uint32_t objnum : compressed_objnums) {
      const FX_FILESIZE off = archive_->CurrentOffset();
      if (off < 0 || off > kMaxTenDigitXrefOffset) {
        return FlattenXRefStreamAsciiResult::kNotApplicable;
      }
      RetainPtr<const CPDF_Object> obj = effective_reader.Read(objnum);
      if (!obj) {
        return FlattenXRefStreamAsciiResult::kNotApplicable;
      }
      if (!WriteIndirectObj(objnum, obj.Get())) {
        failure_reason_ = FailureReason::kArchiveError;
        return FlattenXRefStreamAsciiResult::kArchiveError;
      }
      object_offsets_[objnum] = off;
      last_obj_num_ = std::max(last_obj_num_, objnum);
    }
    const FX_FILESIZE post_offset = archive_->CurrentOffset();
    if (post_offset < 0 || post_offset > kMaxTenDigitXrefOffset) {
      return FlattenXRefStreamAsciiResult::kNotApplicable;
    }
  }
  return FlattenXRefStreamAsciiResult::kFlattened;
}
#endif

// EmbedPDF(baidu-large-file-64bit): flatten (2 GiB, 4 GiB] incremental XRef
// streams to /W[1 4 2] without /Prev because upstream PDFium rejects negative
// signed 32-bit /Prev in LoadCrossRefStream(). Skip when the document carries
// digital signatures so existing signature revision chains stay intact.
bool CPDF_Creator::CanFlattenIncrementalXRefStream32() const {
  if (!is_incremental_ || !parser_ || !parser_->IsXRefStream() ||
      require_new_changing_id_ ||
      !HasXRefSectionAboveSigned32Bit(parser_.get())) {
    return false;
  }
  const CPDF_CrossRefTable* table = parser_->GetCrossRefTable();
  if (!table || xref_start_ < 0 || xref_start_ > kMaxFourByteXrefOffset) {
    return false;
  }
  const uint32_t max_obj_num = std::max(last_obj_num_, parser_->GetLastObjNum());
  if (max_obj_num > std::numeric_limits<uint32_t>::max() - 2) {
    return false;
  }
  for (const auto& [objnum, offset] : object_offsets_) {
    (void)objnum;
    if (offset < 0 || offset > kMaxFourByteXrefOffset) {
      return false;
    }
  }
  for (const auto& [objnum, info] : table->objects_info()) {
    if (pdfium::Contains(object_offsets_, objnum)) {
      continue;
    }
    if (info.type == CPDF_CrossRefTable::ObjectType::kNormal) {
      if (info.pos < 0 || info.pos > kMaxFourByteXrefOffset) {
        return false;
      }
    } else if (info.type == CPDF_CrossRefTable::ObjectType::kCompressed) {
      if (info.archive.obj_index > 0xffff) {
        return false;
      }
    }
  }
  if (HasExistingSignature()) {
    return false;
  }
  return true;
}

// EmbedPDF(layer-save, save-traversal): an incremental save writes the objects
// that differ from the base and that a saved root still reaches, and records
// whether any differ from what the layer loaded. Replaces
// InitNewObjNumOffsets().
void CPDF_Creator::PrepareIncrementalObjects() {
  struct Change {
    bool differs_from_base;
    bool differs_from_loaded;
  };

  std::map<uint32_t, Change> candidates;
  const auto* layer = CPDF_LayerDocument::FromDocument(document_);
  const InputWriteContext original_context(parser_);
  const InputWriteContext loaded_context(parser_, layer);
  CPDF_SaveObjectReader original_reader(
      document_, CPDF_SaveObjectReader::Version::kOriginal);

  // Compare only objects already in the document/overlay. Parsing a twin uses
  // the original bytes and a private bounded cache, never the edited object
  // or the shared base's lazy-loading path.
  for (const auto& [object_number, object] : *document_) {
    if (object->GetObjNum() == CPDF_Object::kInvalidObjNum) {
      continue;
    }
    auto base_twin = original_reader.Read(object_number);
    const bool differs_from_base =
        !base_twin ||
        GetObjectGeneration(object_number) !=
            original_context.GetObjectGeneration(object_number) ||
        !CPDF_SameEffectiveValue(object.Get(), base_twin.Get(), this,
                                 &original_context);
    auto loaded_twin =
        layer ? layer->FindLoadedDeltaTwin(object_number) : nullptr;
    bool differs_from_loaded = differs_from_base;
    if (loaded_twin) {
      differs_from_loaded =
          GetObjectGeneration(object_number) !=
              loaded_context.GetObjectGeneration(object_number) ||
          !CPDF_SameEffectiveValue(object.Get(), loaded_twin.Get(), this,
                                   &loaded_context);
    }
    if (differs_from_base || differs_from_loaded) {
      candidates.emplace(object_number,
                         Change{differs_from_base, differs_from_loaded});
    }
  }

  if (candidates.empty()) {
    return;
  }

  // An unchanged document needs neither a graph walk nor an empty revision.
  // Changed candidates still need a path from a saved root: detached objects
  // must not resurrect an edit or prevent an otherwise unchanged save.
  CPDF_SaveObjectReader effective_reader(document_);
  // Editing a page usually loads its path through the page tree. Follow those
  // already-loaded edges first, before opening unrelated resource graphs.
  // Every visited object still needs a proven path from a saved root.
  SaveObjectWorklist pending(&effective_reader);
  for (uint32_t number : trailer_->roots()) {
    pending.Add(number);
  }

  while (!candidates.empty() && !pending.empty()) {
    const uint32_t object_number = pending.TakeNext();
    auto candidate = candidates.find(object_number);
    if (candidate != candidates.end()) {
      if (candidate->second.differs_from_base) {
        new_obj_num_array_.push_back(object_number);
      }
      changed_since_load_ |= candidate->second.differs_from_loaded;
      candidates.erase(candidate);
      if (candidates.empty()) {
        break;
      }
    }
    for (uint32_t reference : effective_reader.ReferencesFor(object_number)) {
      pending.Add(reference);
    }
  }
  std::ranges::sort(new_obj_num_array_);
}

CPDF_Creator::Stage CPDF_Creator::WriteDoc_Stage1() {
  DCHECK(stage_ > Stage::kInvalid || stage_ < Stage::kInitWriteObjs20);
  if (stage_ == Stage::kInit0) {
    if (!parser_ || (security_changed_ && is_original_)) {
      is_incremental_ = false;
    }

    stage_ = Stage::kWriteHeader10;
  }
  if (stage_ == Stage::kWriteHeader10) {
    if (!is_incremental_) {
      if (!archive_->WriteString("%PDF-")) {
        return Stage::kInvalid;
      }

      int32_t version = 17;
      if (file_version_) {
        version = file_version_;
      } else if (parser_) {
        version = parser_->GetFileVersion();
      }

      if (!archive_->WriteDWord(version / 10) || !archive_->WriteString(".") ||
          !archive_->WriteDWord(version % 10) ||
          !archive_->WriteString("\r\n%\xA1\xB3\xC5\xD7\r\n")) {
        return Stage::kInvalid;
      }
      stage_ = Stage::kInitWriteObjs20;
    } else {
      // EmbedPDF(layer-save): an append-only delta continues from the end of
      // the layer's base and loaded delta.
      saved_offset_ = is_incremental_append_only_
                          ? document_->GetLayerAppendBaseOffset()
                          : parser_->GetDocumentSize();
      stage_ = Stage::kWriteIncremental15;
    }
  }
  if (stage_ == Stage::kWriteIncremental15) {
    // EmbedPDF(layer-save): an append-only delta copies no original bytes.
    if (is_original_ && !is_incremental_append_only_ && saved_offset_ > 0) {
      if (!parser_->WriteToArchive(archive_.get(), saved_offset_)) {
        failure_reason_ = FailureReason::kArchiveError;
        return Stage::kInvalid;
      }
    }
    if (is_original_ && parser_->GetLastXRefOffset() == 0) {
      for (uint32_t num = 0; num <= parser_->GetLastObjNum(); ++num) {
        if (parser_->IsObjectFree(num)) {
          continue;
        }

        object_offsets_[num] = parser_->GetObjectPositionOrZero(num);
      }
    }
    stage_ = Stage::kInitWriteObjs20;
  }
  // EmbedPDF(layer-save): no InitNewObjNumOffsets() here: Create() picks the
  // objects an incremental save writes (PrepareIncrementalObjects()).
  return stage_;
}

CPDF_Creator::Stage CPDF_Creator::WriteDoc_Stage2() {
  DCHECK(stage_ >= Stage::kInitWriteObjs20 ||
         stage_ < Stage::kInitWriteXRefs80);
  if (stage_ == Stage::kInitWriteObjs20) {
    // EmbedPDF(save-traversal): a full save writes what WriteFullDocument()
    // reaches from the trailer's roots, new objects included; the old-objects
    // stage (kWriteOldObjs21) is gone.
    if (!is_incremental_) {
      if (!WriteFullDocument()) {
        return Stage::kInvalid;
      }
      stage_ = Stage::kWriteEncryptDict27;
    } else {
      stage_ = Stage::kInitWriteNewObjs25;
    }
  }
  if (stage_ == Stage::kInitWriteNewObjs25) {
    cur_obj_num_ = 0;
    stage_ = Stage::kWriteNewObjs26;
  }
  if (stage_ == Stage::kWriteNewObjs26) {
    if (!WriteNewObjs()) {
      return Stage::kInvalid;
    }

    stage_ = Stage::kWriteEncryptDict27;
  }
  if (stage_ == Stage::kWriteEncryptDict27) {
    if (encrypt_dict_ && encrypt_dict_->IsInline()) {
      // EmbedPDF(save-traversal): the number the trailer gives the encryption
      // dictionary (BuildTrailer()).
      const uint32_t encryption_number = trailer_->encryption_number();
      last_obj_num_ = std::max(last_obj_num_, encryption_number);
      FX_FILESIZE saveOffset = archive_->CurrentOffset();
      if (!WriteIndirectObj(encryption_number, encrypt_dict_.Get())) {
        return Stage::kInvalid;
      }

      object_offsets_[encryption_number] = saveOffset;
      if (is_incremental_) {
        new_obj_num_array_.push_back(encryption_number);
      }
    }
    stage_ = Stage::kInitWriteXRefs80;
  }
  return stage_;
}

CPDF_Creator::Stage CPDF_Creator::WriteDoc_Stage3() {
  DCHECK(stage_ >= Stage::kInitWriteXRefs80 ||
         stage_ < Stage::kWriteTrailerAndFinish90);

  uint32_t dwLastObjNum = last_obj_num_;
  if (stage_ == Stage::kInitWriteXRefs80) {
    if (is_incremental_ && skip_empty_revision_ &&
        new_obj_num_array_.empty()) {
      // EmbedPDF(layer-save): an incremental save of a layer with nothing to
      // write appends no revision at all - not even an empty cross-reference
      // section. Standalone output is the base bytes copied through; an
      // append-only delta is empty (the layer equals its base).
      stage_ = Stage::kComplete100;
      return stage_;
    }
#if defined(ARCH_CPU_64_BITS)
    // EmbedPDF(baidu-large-file-64bit): flatten unsigned (4 GiB, 9.31 GiB]
    // XRef-stream saves to cumulative 10-digit ASCII xref without /Prev so
    // 32-bit XRef-stream viewers do not truncate > 4 GiB offsets.
    const FlattenXRefStreamAsciiResult flatten_result =
        TryPrepareFlattenXRefStreamToAscii();
    if (flatten_result == FlattenXRefStreamAsciiResult::kArchiveError) {
      return Stage::kInvalid;
    }
    flatten_xref_stream_to_ascii_ =
        flatten_result == FlattenXRefStreamAsciiResult::kFlattened;
    dwLastObjNum = last_obj_num_;
#endif
    xref_start_ = archive_->CurrentOffset();
#if defined(ARCH_CPU_64_BITS)
    // EmbedPDF(baidu-large-file-64bit): beyond 10 decimal digits (~9.31 GiB),
    // automatically emit a 64-bit XRef stream in Stage 4 instead of failing.
    if (xref_start_ > kMaxTenDigitXrefOffset) {
      force_64bit_xref_stream_ = true;
      flatten_xref_stream_to_ascii_ = false;
      stage_ = Stage::kWriteTrailerAndFinish90;
    } else
#endif
    // EmbedPDF(layer-save): an append-only delta matches the base's
    // cross-reference kind (ISO 32000-1 7.5.8.4).
    // EmbedPDF(baidu-large-file-64bit): unsigned (4 GiB, 9.31 GiB] flattened
    // XRef-stream saves intentionally emit a cumulative 10-digit ASCII xref.
    if (!is_incremental_ || !parser_->IsXRefStream()
#if defined(ARCH_CPU_64_BITS)
        || flatten_xref_stream_to_ascii_
#endif
    ) {
      // EmbedPDF(baidu-large-file-64bit): compute once per save and reuse in
      // kWriteXrefsNotIncremental81 and WriteDoc_Stage4().
      flatten_incremental_ascii_ =
#if defined(ARCH_CPU_64_BITS)
          flatten_xref_stream_to_ascii_ ||
#endif
          (is_incremental_ && parser_ && parser_->GetLastXRefOffset() != 0 &&
           CanFlattenIncrementalAsciiXRef());
      if (!is_incremental_ || parser_->GetLastXRefOffset() == 0 ||
          flatten_incremental_ascii_) {
        // EmbedPDF(complete-xref): the subsection header is written with the
        // entries (kWriteXrefsNotIncremental81).
        if (!archive_->WriteString("xref\r\n")) {
          return Stage::kInvalid;
        }

        stage_ = Stage::kWriteXrefsNotIncremental81;
      } else {
        if (!archive_->WriteString("xref\r\n")) {
          return Stage::kInvalid;
        }

        cur_obj_num_ = 0;
        stage_ = Stage::kWriteXrefsIncremental82;
      }
    } else {
      stage_ = Stage::kWriteTrailerAndFinish90;
    }
  }
  if (stage_ == Stage::kWriteXrefsNotIncremental81) {
    // EmbedPDF(complete-xref): the file's only table is one subsection, from
    // object 0 through the last object number (ISO 32000-1 7.5.4). A number
    // no written object holds - reserved by an editing session and never
    // used, deleted, or no longer reached - is a free entry. Entry 0 heads
    // the list of free entries, each links to the next higher one, and the
    // last links back to 0. A free entry's generation is 0, the generation a
    // new object at that number starts with. Upstream wrote a subsection per
    // run of written objects and gave the numbers between runs no entry;
    // Acrobat then can't judge the changes a later revision makes.
    // EmbedPDF(baidu-large-file-64bit): when flattening an incremental ASCII
    // xref above INT32_MAX, consult parser_->GetCrossRefTable() for untouched
    // base objects without mutating object_offsets_.
    const bool flatten_incremental_ascii = flatten_incremental_ascii_;
    const uint32_t max_obj_num =
        flatten_incremental_ascii
            ? std::max(dwLastObjNum, parser_->GetLastObjNum())
            : dwLastObjNum;
    const CPDF_CrossRefTable* base_table =
        flatten_incremental_ascii ? parser_->GetCrossRefTable() : nullptr;
    std::vector<uint32_t> free_numbers;
    for (uint32_t number = 1; number <= max_obj_num; ++number) {
      if (pdfium::Contains(object_offsets_, number)) {
        continue;
      }
      if (base_table) {
        const auto* base_info = base_table->GetObjectInfo(number);
        if (base_info &&
            base_info->type == CPDF_CrossRefTable::ObjectType::kNormal) {
          continue;
        }
      }
      free_numbers.push_back(number);
    }
    FX_SAFE_UINT32 entry_count = max_obj_num;
    entry_count += 1;
    if (!entry_count.IsValid()) {
      return Stage::kInvalid;
    }
    const uint32_t first_free = free_numbers.empty() ? 0 : free_numbers[0];
    ByteString str = ByteString::Format("0 %u\r\n", entry_count.ValueOrDie()) +
                     FormatXrefOffset10(first_free) + " 65535 f\r\n";
    if (!archive_->WriteString(str.AsStringView())) {
      return Stage::kInvalid;
    }
    size_t next_free = 0;
    // EmbedPDF(baidu-large-file-64bit): walk max_obj_num so flattened ASCII
    // tables include untouched base entries beyond last_obj_num_.
    for (uint32_t objnum = 1; objnum <= max_obj_num; ++objnum) {
      if (next_free < free_numbers.size() &&
          free_numbers[next_free] == objnum) {
        ++next_free;
        const uint32_t link =
            next_free < free_numbers.size() ? free_numbers[next_free] : 0;
        str = FormatXrefOffset10(link) + " 00000 f\r\n";
      } else {
        // EmbedPDF(save-generations, layer-save): each entry carries its
        // object's generation, and only an offset an entry can hold.
        FX_FILESIZE offset = 0;
        uint32_t generation = 0;
        auto emitted = object_offsets_.find(objnum);
        if (emitted != object_offsets_.end()) {
          offset = emitted->second;
          generation = GetObjectGeneration(objnum);
        } else {
          DCHECK(base_table);
          const auto* base_info = base_table->GetObjectInfo(objnum);
          DCHECK(base_info &&
                 base_info->type == CPDF_CrossRefTable::ObjectType::kNormal);
          offset = base_info->pos;
          generation = base_info->gennum;
        }
        if (!CheckEmittedOffset(offset)) {
          return Stage::kInvalid;
        }
        // EmbedPDF(baidu-large-file-64bit): format either the emitted object's
        // generation or the untouched base entry's generation.
        str = FormatXrefOffset10(offset) +
              ByteString::Format(" %05u n\r\n", generation);
      }
      if (!archive_->WriteString(str.AsStringView())) {
        return Stage::kInvalid;
      }
    }
    stage_ = Stage::kWriteTrailerAndFinish90;
  }
  if (stage_ == Stage::kWriteXrefsIncremental82) {
    ByteString str;
    uint32_t iCount = fxcrt::CollectionSize<uint32_t>(new_obj_num_array_);
    uint32_t i = cur_obj_num_;
    while (i < iCount) {
      size_t j = i;
      uint32_t objnum = new_obj_num_array_[i];
      while (j < iCount) {
        if (++j == iCount) {
          break;
        }
        uint32_t dwCurrent = new_obj_num_array_[j];
        if (dwCurrent - objnum > 1) {
          break;
        }
        objnum = dwCurrent;
      }
      objnum = new_obj_num_array_[i];
      if (objnum == 1) {
        str = ByteString::Format("0 %d\r\n0000000000 65535 f\r\n", j - i + 1);
      } else {
        str = ByteString::Format("%d %d\r\n", objnum, j - i);
      }

      if (!archive_->WriteString(str.AsStringView())) {
        return Stage::kInvalid;
      }

      while (i < j) {
        objnum = new_obj_num_array_[i++];
        // EmbedPDF(save-generations, layer-save): each entry carries its
        // object's generation, and only an offset an entry can hold.
        const FX_FILESIZE offset = object_offsets_[objnum];
        if (!CheckEmittedOffset(offset)) {
          return Stage::kInvalid;
        }
        str = FormatXrefOffset10(offset) +
              ByteString::Format(" %05u n\r\n", GetObjectGeneration(objnum));
        if (!archive_->WriteString(str.AsStringView())) {
          return Stage::kInvalid;
        }
      }
    }
    stage_ = Stage::kWriteTrailerAndFinish90;
  }
  return stage_;
}

CPDF_Creator::Stage CPDF_Creator::WriteDoc_Stage4() {
  DCHECK_GE(stage_, Stage::kWriteTrailerAndFinish90);

  // EmbedPDF(layer-save): an append-only delta matches the base's
  // cross-reference kind (ISO 32000-1 7.5.8.4).
  // EmbedPDF(baidu-large-file-64bit): omit XRef stream when flattened to
  // cumulative 10-digit ASCII xref for unsigned (4 GiB, 9.31 GiB] saves.
  bool bXRefStream = is_incremental_ && parser_->IsXRefStream();
#if defined(ARCH_CPU_64_BITS)
  bXRefStream = bXRefStream && !flatten_xref_stream_to_ascii_;
  // EmbedPDF(baidu-large-file-64bit): force 64-bit XRef stream above 9.31 GiB.
  bXRefStream = force_64bit_xref_stream_ || bXRefStream;
#endif
  // EmbedPDF(baidu-large-file-64bit): determine 64-bit vs flattened 32-bit
  // XRef stream mode before writing the stream object number, /Size, or /Prev.
  bool use_64bit_entries = false;
#if defined(ARCH_CPU_64_BITS)
  if (bXRefStream) {
    use_64bit_entries =
        force_64bit_xref_stream_ || xref_start_ > kMaxFourByteXrefOffset;
    if (!use_64bit_entries) {
      for (const auto& [object_number, offset] : object_offsets_) {
        if (offset > kMaxFourByteXrefOffset) {
          use_64bit_entries = true;
          break;
        }
      }
    }
  }
#endif
  // EmbedPDF(baidu-large-file-64bit): reuse cached ASCII flatten decision.
  const bool flatten_incremental_ascii =
      !bXRefStream && flatten_incremental_ascii_;
  const bool flatten_xref_stream_32 =
      bXRefStream && !use_64bit_entries && CanFlattenIncrementalXRefStream32();
  const uint32_t effective_last_obj_num =
      (flatten_incremental_ascii || flatten_xref_stream_32)
          ? std::max(last_obj_num_, parser_->GetLastObjNum())
          : last_obj_num_;
  FX_SAFE_UINT32 trailer_size = effective_last_obj_num;
  trailer_size += bXRefStream ? 2 : 1;
  if (!trailer_size.IsValid()) {
    return Stage::kInvalid;
  }
  const uint32_t xref_object_number = effective_last_obj_num + 1;
  if (!bXRefStream) {
    if (!archive_->WriteString("trailer\r\n<<")) {
      return Stage::kInvalid;
    }
  } else {
    // EmbedPDF(bug-fix): the number the stream's own entry lists (below).
    if (!archive_->WriteDWord(xref_object_number) ||
        !archive_->WriteString(" 0 obj <<")) {
      return Stage::kInvalid;
    }
  }

  // EmbedPDF(save-traversal, save-generations): the trailer BuildTrailer()
  // chose: its copied entries, then /Root, /Info and /Encrypt with their
  // generations.
  for (const auto& [key, value] : trailer_->copied_entries()) {
    if (!archive_->WriteString("/") ||
        !archive_->WriteString(PDF_NameEncode(key).AsStringView()) ||
        !value->WriteTo(archive_.get(), nullptr, this)) {
      return Stage::kInvalid;
    }
  }
  if (trailer_->root_number()) {
    if (!archive_->WriteString("\r\n/Root") ||
        !WriteReference(trailer_->root_number()) ||
        !archive_->WriteString("\r\n")) {
      return Stage::kInvalid;
    }
  }
  if (trailer_->info_number()) {
    if (!archive_->WriteString("/Info") ||
        !WriteReference(trailer_->info_number()) ||
        !archive_->WriteString("\r\n")) {
      return Stage::kInvalid;
    }
  }
  if (trailer_->encryption_number()) {
    if (!archive_->WriteString("/Encrypt") ||
        !WriteReference(trailer_->encryption_number()) ||
        !archive_->WriteString(" ")) {
      return Stage::kInvalid;
    }
  }

  // EmbedPDF(save-traversal): /Size can't overflow, and an incremental save
  // never shrinks it below the input's.
  // EmbedPDF(baidu-large-file-64bit): self-contained flattened tables without
  // /Prev emit an exact 0..N subsection so /Size matches their entry count.
#if defined(ARCH_CPU_64_BITS)
  const bool omit_prev_for_flatten =
      flatten_xref_stream_32 || flatten_xref_stream_to_ascii_;
#else
  const bool omit_prev_for_flatten = flatten_xref_stream_32;
#endif
  uint32_t size = trailer_size.ValueOrDie();
  if (is_incremental_ && !omit_prev_for_flatten) {
    const int original_size =
        parser_->GetCombinedTrailer()->GetIntegerFor("Size");
    if (original_size > 0) {
      size = std::max(size, static_cast<uint32_t>(original_size));
    }
  }
  if (!archive_->WriteString("/Size ") || !archive_->WriteDWord(size)) {
    return Stage::kInvalid;
  }
  // EmbedPDF(baidu-large-file-64bit): omit /Prev for flattened (2 GiB, 9.31 GiB]
  // unsigned XRef-stream saves so 32-bit readers never touch the old XRef stream.
  if (is_incremental_ && !omit_prev_for_flatten) {
    FX_FILESIZE prev = parser_->GetLastXRefOffset();
    if (prev) {
      if (!archive_->WriteString("/Prev ") || !archive_->WriteFilesize(prev)) {
        return Stage::kInvalid;
      }
    }
  }
  if (id_array_) {
    // EmbedPDF(save-generations): writers carry the write context.
    if (!archive_->WriteString(("/ID")) ||
        !id_array_->WriteTo(archive_.get(), nullptr, this)) {
      return Stage::kInvalid;
    }
  }
  if (!bXRefStream) {
    if (!archive_->WriteString(">>")) {
      return Stage::kInvalid;
    }
  } else {
    // EmbedPDF(bug-fix, save-generations): a cross-reference stream is a
    // stream object with a /Type, closed by endobj like any other (ISO
    // 32000-2 7.5.8); upstream wrote neither, and readers that walk objects
    // (the trailer-end scanner, pyHanko) stop at a missing one. Include the
    // xref stream's own entry. Two bytes cover every generation allowed by
    // PDF, including generations above 255.
    object_offsets_[xref_object_number] = xref_start_;
#if defined(ARCH_CPU_64_BITS)
    // EmbedPDF(baidu-large-file-64bit): switch from /W[0 4 2] to 8-byte offsets
    // when any entry exceeds 4 GiB, and emit full /W[1 8 2] XRef stream on
    // forced non-incremental saves above 9.31 GiB. Keep <= 4 GiB identical.
    if (use_64bit_entries) {
      const bool full_xref_stream =
          !is_incremental_ || !parser_ || parser_->GetLastXRefOffset() == 0;
      if (full_xref_stream) {
        std::vector<uint32_t> free_numbers;
        for (uint32_t number = 1; number <= last_obj_num_; ++number) {
          if (!pdfium::Contains(object_offsets_, number)) {
            free_numbers.push_back(number);
          }
        }
        FX_SAFE_FILESIZE length = static_cast<FX_FILESIZE>(xref_object_number);
        length += 1;
        length *= 11;
        if (!length.IsValid() ||
            !archive_->WriteString("/Type/XRef/W[1 8 2]/Index[0 ") ||
            !archive_->WriteDWord(xref_object_number + 1) ||
            !archive_->WriteString("]/Length ") ||
            !archive_->WriteFilesize(length.ValueOrDie()) ||
            !archive_->WriteString(">>stream\r\n")) {
          return Stage::kInvalid;
        }
        const uint32_t first_free = free_numbers.empty() ? 0 : free_numbers[0];
        if (!OutputFullIndex64(archive_.get(), 0, first_free, 65535)) {
          return Stage::kInvalid;
        }
        size_t next_free = 0;
        for (uint32_t objnum = 1; objnum <= last_obj_num_; ++objnum) {
          if (next_free < free_numbers.size() &&
              free_numbers[next_free] == objnum) {
            ++next_free;
            const uint32_t link =
                next_free < free_numbers.size() ? free_numbers[next_free] : 0;
            if (!OutputFullIndex64(archive_.get(), 0, link, 0)) {
              return Stage::kInvalid;
            }
          } else {
            const FX_FILESIZE offset = object_offsets_[objnum];
            if (!CheckEmittedOffset(offset) ||
                !OutputFullIndex64(archive_.get(), 1,
                                   static_cast<uint64_t>(offset),
                                   GetObjectGeneration(objnum))) {
              return Stage::kInvalid;
            }
          }
        }
        if (!CheckEmittedOffset(xref_start_) ||
            !OutputFullIndex64(archive_.get(), 1,
                               static_cast<uint64_t>(xref_start_), 0)) {
          return Stage::kInvalid;
        }
      } else {
        if (!archive_->WriteString("/Type/XRef/W[0 8 2]/Index[")) {
          return Stage::kInvalid;
        }
        for (const auto& [object_number, offset] : object_offsets_) {
          if (!archive_->WriteDWord(object_number) ||
              !archive_->WriteString(" 1 ")) {
            return Stage::kInvalid;
          }
        }
        FX_SAFE_FILESIZE length =
            static_cast<FX_FILESIZE>(object_offsets_.size());
        length *= 10;
        if (!length.IsValid() || !archive_->WriteString("]/Length ") ||
            !archive_->WriteFilesize(length.ValueOrDie()) ||
            !archive_->WriteString(">>stream\r\n")) {
          return Stage::kInvalid;
        }
        for (const auto& [object_number, offset] : object_offsets_) {
          const uint32_t generation = object_number == xref_object_number
                                          ? 0
                                          : GetObjectGeneration(object_number);
          if (!CheckEmittedOffset(offset) ||
              !OutputIndex64(archive_.get(), offset, generation)) {
            return Stage::kInvalid;
          }
        }
      }
      if (!archive_->WriteString("\r\nendstream\r\nendobj")) {
        return Stage::kInvalid;
      }
    } else
#endif
    {
      // EmbedPDF(baidu-large-file-64bit): emit cumulative /Type/XRef/W[1 4 2]
      // stream without /Prev for (2 GiB, 4 GiB] incremental saves.
      if (flatten_xref_stream_32) {
        const CPDF_CrossRefTable* base_table = parser_->GetCrossRefTable();
        std::vector<uint32_t> free_numbers;
        for (uint32_t number = 1; number <= effective_last_obj_num; ++number) {
          if (pdfium::Contains(object_offsets_, number)) {
            continue;
          }
          const auto* base_info =
              base_table ? base_table->GetObjectInfo(number) : nullptr;
          if (base_info &&
              (base_info->type == CPDF_CrossRefTable::ObjectType::kNormal ||
               base_info->type ==
                   CPDF_CrossRefTable::ObjectType::kCompressed)) {
            continue;
          }
          free_numbers.push_back(number);
        }
        FX_SAFE_UINT32 length = xref_object_number;
        length += 1;
        length *= 7;
        if (!length.IsValid() ||
            !archive_->WriteString("/Type/XRef/W[1 4 2]/Index[0 ") ||
            !archive_->WriteDWord(xref_object_number + 1) ||
            !archive_->WriteString("]/Length ") ||
            !archive_->WriteDWord(length.ValueOrDie()) ||
            !archive_->WriteString(">>stream\r\n")) {
          return Stage::kInvalid;
        }
        const uint32_t first_free = free_numbers.empty() ? 0 : free_numbers[0];
        if (!OutputFullIndex32(archive_.get(), 0, first_free, 65535)) {
          return Stage::kInvalid;
        }
        size_t next_free = 0;
        for (uint32_t objnum = 1; objnum <= effective_last_obj_num; ++objnum) {
          if (next_free < free_numbers.size() &&
              free_numbers[next_free] == objnum) {
            ++next_free;
            const uint32_t link =
                next_free < free_numbers.size() ? free_numbers[next_free] : 0;
            if (!OutputFullIndex32(archive_.get(), 0, link, 0)) {
              return Stage::kInvalid;
            }
          } else {
            auto emitted = object_offsets_.find(objnum);
            if (emitted != object_offsets_.end()) {
              if (!CheckEmittedOffset(emitted->second) ||
                  !OutputFullIndex32(archive_.get(), 1,
                                     static_cast<uint32_t>(emitted->second),
                                     GetObjectGeneration(objnum))) {
                return Stage::kInvalid;
              }
            } else {
              DCHECK(base_table);
              const auto* base_info = base_table->GetObjectInfo(objnum);
              DCHECK(base_info);
              if (base_info->type == CPDF_CrossRefTable::ObjectType::kNormal) {
                if (!CheckEmittedOffset(base_info->pos) ||
                    !OutputFullIndex32(archive_.get(), 1,
                                       static_cast<uint32_t>(base_info->pos),
                                       base_info->gennum)) {
                  return Stage::kInvalid;
                }
              } else {
                DCHECK_EQ(base_info->type,
                          CPDF_CrossRefTable::ObjectType::kCompressed);
                if (!OutputFullIndex32(archive_.get(), 2,
                                       base_info->archive.obj_num,
                                       base_info->archive.obj_index)) {
                  return Stage::kInvalid;
                }
              }
            }
          }
        }
        if (!CheckEmittedOffset(xref_start_) ||
            !OutputFullIndex32(archive_.get(), 1,
                               static_cast<uint32_t>(xref_start_), 0)) {
          return Stage::kInvalid;
        }
      } else {
        if (!archive_->WriteString("/Type/XRef/W[0 4 2]/Index[")) {
          return Stage::kInvalid;
        }
        for (const auto& [object_number, offset] : object_offsets_) {
          if (!archive_->WriteDWord(object_number) ||
              !archive_->WriteString(" 1 ")) {
            return Stage::kInvalid;
          }
        }
        FX_SAFE_UINT32 length = object_offsets_.size();
        length *= 6;
        if (!length.IsValid() || !archive_->WriteString("]/Length ") ||
            !archive_->WriteDWord(length.ValueOrDie()) ||
            !archive_->WriteString(">>stream\r\n")) {
          return Stage::kInvalid;
        }
        for (const auto& [object_number, offset] : object_offsets_) {
          const uint32_t generation = object_number == xref_object_number
                                          ? 0
                                          : GetObjectGeneration(object_number);
          if (!CheckEmittedOffset(offset) ||
              !OutputIndex(archive_.get(), offset, generation)) {
            return Stage::kInvalid;
          }
        }
      }
      if (!archive_->WriteString("\r\nendstream\r\nendobj")) {
        return Stage::kInvalid;
      }
    }
  }

  if (!archive_->WriteString("\r\nstartxref\r\n") ||
      !archive_->WriteFilesize(xref_start_) ||
      !archive_->WriteString("\r\n%%EOF\r\n")) {
    return Stage::kInvalid;
  }

  stage_ = Stage::kComplete100;
  return stage_;
}

bool CPDF_Creator::Create(Mask<CreateFlags> flags, int32_t file_version) {
  // EmbedPDF(layer-save): GetFailureReason() says why a save failed.
  failure_reason_ = FailureReason::kNone;
  // EmbedPDF(layer-transaction): a layer's open transaction is not part of the
  // document until it commits, and saving walks only committed objects.
  // Refuse rather than write a document that is neither the state before the
  // transaction nor after it.
  if (const CPDF_LayerDocument* layer =
          CPDF_LayerDocument::FromDocument(document_.get());
      layer && layer->InTransaction()) {
    return false;
  }
  if (flags & ~kAllValidFlags) {
    flags = CreateFlags::kNone;
  }

  if (flags == CreateFlags::kRemoveSecurityDeprecated ||
      (flags & CreateFlags::kRemoveSecurity)) {
    RemoveSecurity();
  }

  if (flags.TestAll(kConflictingFlags)) {
    flags.Clear(kConflictingFlags);
  }

  is_incremental_ = !!(flags & CreateFlags::kIncremental);
  // EmbedPDF(layer-save): an append-only save writes only the new revision;
  // its offsets count from the end of the layer's base and loaded delta.
  is_incremental_append_only_ = !!(flags & CreateFlags::kIncrementalAppendOnly);
  if (is_incremental_append_only_ && !is_incremental_) {
    failure_reason_ = FailureReason::kOther;
    return false;
  }
  is_original_ = !(flags & CreateFlags::kNoOriginal);
  subset_new_fonts_ = !!(flags & CreateFlags::kSubsetNewFonts);
  if (is_incremental_append_only_ && parser_) {
    static_cast<FileBufferArchive*>(archive_.get())
        ->SetNotionalStartOffset(document_->GetLayerAppendBaseOffset());
  }
#if defined(ARCH_CPU_64_BITS)
  // EmbedPDF(baidu-large-file-64bit): apply test notional start offset.
  else if (testing_start_offset_ > 0) {
    static_cast<FileBufferArchive*>(archive_.get())
        ->SetNotionalStartOffset(testing_start_offset_);
  }
#endif

  if (file_version >= 10 && file_version <= 17) {
    file_version_ = file_version;
  }

  stage_ = Stage::kInit0;
  last_obj_num_ = document_->GetLastObjNum();
  object_offsets_.clear();
  new_obj_num_array_.clear();
  // EmbedPDF(baidu-large-file-64bit): reset forced 64-bit XRef stream flag.
#if defined(ARCH_CPU_64_BITS)
  force_64bit_xref_stream_ = false;
  flatten_xref_stream_to_ascii_ = false;
#endif
  // EmbedPDF(baidu-large-file-64bit): reset cached ASCII flatten decision.
  flatten_incremental_ascii_ = false;
  // EmbedPDF(layer-save): what this save finds about the layer.
  changed_since_load_ = false;
  decided_unchanged_ = false;
  skip_empty_revision_ = false;

  // EmbedPDF(save-security): no save without a secure new identifier.
  if (!InitID()) {
    failure_reason_ = FailureReason::kOther;
    return false;
  }
  // EmbedPDF(save-traversal): pick the trailer, root, /Info and /Encrypt once,
  // before writing.
  if (!BuildTrailer()) {
    failure_reason_ = FailureReason::kOther;
    return false;
  }
  // EmbedPDF(layer-save): decided here as well as in WriteDoc_Stage1(), so an
  // incremental save picks the objects that changed before it writes. With
  // kSkipIfUnchangedSinceLoad and nothing changed since load, it writes
  // nothing.
  if (!parser_ || (security_changed_ && is_original_)) {
    is_incremental_ = false;
  }
  if (is_incremental_) {
    skip_empty_revision_ = true;
    PrepareIncrementalObjects();
    if (!changed_since_load_ &&
        !!(flags & CreateFlags::kSkipIfUnchangedSinceLoad)) {
      // A reopened layer may differ from the base but equal its loaded delta.
      // Let the caller retain those loaded bytes verbatim.
      decided_unchanged_ = true;
      stage_ = Stage::kInvalid;
      return true;
    }
  }
  const bool result = Continue();
  if (!result && failure_reason_ == FailureReason::kNone) {
    failure_reason_ = FailureReason::kOther;
  }
  return result;
}

// EmbedPDF(save-traversal): one trailer for the whole save: the root, /Info
// and /Encrypt it names and the entries it copies (CPDF_SaveTrailer).
bool CPDF_Creator::BuildTrailer() {
  uint32_t encryption_number = encrypt_dict_ ? encrypt_dict_->GetObjNum() : 0;
  if (encrypt_dict_ && encrypt_dict_->IsInline()) {
    FX_SAFE_UINT32 next_number = document_->GetLastObjNum();
    next_number += 1;
    if (!next_number.IsValid()) {
      return false;
    }
    encryption_number = next_number.ValueOrDie();
  }
  trailer_ = std::make_unique<CPDF_SaveTrailer>(
      parser_ ? parser_->GetCombinedTrailer() : nullptr,
      document_->GetRoot()->GetObjNum(), document_->GetInfoObjectNumber(),
      parser_ ? parser_->GetInfoObjNum() : 0, encrypt_dict_, encryption_number,
      id_array_);
  return true;
}

// EmbedPDF(save-security): every new half comes from AppendNewIDHalf(). With
// no old identifier, the second half repeats the new first half.
bool CPDF_Creator::InitID() {
  DCHECK(!id_array_);

  id_array_ = document_->New<CPDF_Array>();
  // EmbedPDF(annot-appearance): a created document can carry a preset
  // identifier, so a canonical stamp drawing is the same bytes every time.
  // EmbedPDF(baidu-large-attachment-64bit): honor preset /ID when base parser
  // had none (e.g. R=4 encryption configured on a loaded PDF without /ID).
  RetainPtr<const CPDF_Array> pOldIDArray =
      (parser_ && parser_->GetIDArray()) ? parser_->GetIDArray()
                                         : document_->GetFileIdentifier();
  RetainPtr<const CPDF_Object> pID1 =
      pOldIDArray ? pOldIDArray->GetObjectAt(0) : nullptr;
  if (pID1) {
    id_array_->Append(pID1->Clone());
  } else if (!AppendNewIDHalf(id_array_.Get())) {
    return false;
  }

  if (pOldIDArray) {
    RetainPtr<const CPDF_Object> pID2 = pOldIDArray->GetObjectAt(1);
    // EmbedPDF(annot-appearance): a preset identifier (a canonical stamp
    // drawing's) is written as given, both halves.
    if ((!parser_ || !parser_->GetIDArray()) && pID2) {
      id_array_->Append(pID2->Clone());
      return true;
    }
    // EmbedPDF(signatures): never for a signing candidate.
    if (is_incremental_ && encrypt_dict_ && pID2 && !require_new_changing_id_) {
      id_array_->Append(pID2->Clone());
      return true;
    }
    return AppendNewIDHalf(id_array_.Get());
  }

  id_array_->Append(id_array_->GetObjectAt(0)->Clone());
  if (encrypt_dict_) {
    DCHECK(parser_);
    int revision = encrypt_dict_->GetIntegerFor("R");
    if ((revision == 2 || revision == 3) &&
        encrypt_dict_->GetByteStringFor("Filter") == "Standard") {
      new_encrypt_dict_ = ToDictionary(encrypt_dict_->Clone());
      encrypt_dict_ = new_encrypt_dict_;
      security_handler_ = pdfium::MakeRetain<CPDF_SecurityHandler>();
      security_handler_->OnCreate(new_encrypt_dict_.Get(), id_array_.Get(),
                                  parser_->GetEncodedPassword());
      security_changed_ = true;
    }
  }
  // EmbedPDF(save-security): every new half this save needed was drawn.
  return true;
}

bool CPDF_Creator::Continue() {
  if (stage_ < Stage::kInit0) {
    return false;
  }

  Stage iRet = Stage::kInit0;
  while (stage_ < Stage::kComplete100) {
    if (stage_ < Stage::kInitWriteObjs20) {
      iRet = WriteDoc_Stage1();
    } else if (stage_ < Stage::kInitWriteXRefs80) {
      iRet = WriteDoc_Stage2();
    } else if (stage_ < Stage::kWriteTrailerAndFinish90) {
      iRet = WriteDoc_Stage3();
    } else {
      iRet = WriteDoc_Stage4();
    }

    if (iRet < stage_) {
      break;
    }
  }

  if (iRet <= Stage::kInit0 || stage_ == Stage::kComplete100) {
    stage_ = Stage::kInvalid;
    return iRet > Stage::kInit0;
  }

  return stage_ > Stage::kInvalid;
}

void CPDF_Creator::RemoveSecurity() {
  security_handler_.Reset();
  security_changed_ = true;
  encrypt_dict_ = nullptr;
  new_encrypt_dict_.Reset();
}

// EmbedPDF(save-security): encryption for a document that wasn't encrypted
// (EPDF_SetEncryption()).
void CPDF_Creator::SetEncryption(
    RetainPtr<CPDF_Dictionary> encrypt_dict,
    RetainPtr<CPDF_SecurityHandler> security_handler) {
  new_encrypt_dict_ = std::move(encrypt_dict);
  encrypt_dict_ = new_encrypt_dict_;
  security_handler_ = std::move(security_handler);
  security_changed_ = true;
}

CPDF_CryptoHandler* CPDF_Creator::GetCryptoHandler() {
  return security_handler_ ? security_handler_->GetCryptoHandler() : nullptr;
}
