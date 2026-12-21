// Copyright 2026 Baidu Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// EmbedPDF(baidu-large-file-64bit): 64-bit UTF-8 path base loading, saving,
// and byte-range digest helpers bypassing 32-bit FPDF_FILEACCESS m_FileLen.

#include "public/epdf_baidu_file.h"

#include <stdio.h>

#include <algorithm>
#include <memory>
#include <limits>
#include <optional>
#include <utility>
#include <vector>

#include "build/build_config.h"
#include "core/fpdfapi/page/cpdf_docpagedata.h"
#include "core/fpdfapi/parser/cpdf_base_document.h"
#include "core/fpdfapi/parser/cpdf_document.h"
#include "core/fpdfapi/render/cpdf_docrenderdata.h"
#include "core/fpdfapi/parser/cpdf_parser.h"
#include "core/fxcrt/bytestring.h"
#include "core/fxcrt/cfx_fileaccess_stream.h"
#include "core/fxcrt/compiler_specific.h"
#include "core/fxcrt/fx_safe_types.h"
#include "core/fxcrt/fx_stream.h"
#include "core/fxcrt/numerics/safe_conversions.h"
#include "core/fxcrt/retain_ptr.h"
#include "core/fxcrt/span.h"
#include "core/fxcrt/widestring.h"
#include "fpdfsdk/cpdfsdk_helpers.h"
#include "fpdfsdk/epdf_hasher.h"

namespace {

constexpr size_t kDigestChunkSize = 262144;

class StdioFileWriter final : public FPDF_FILEWRITE {
 public:
  explicit StdioFileWriter(FILE* fp) : fp_(fp) {
    version = 1;
    WriteBlock = &StdioFileWriter::WriteBlockStatic;
  }

  bool failed() const { return failed_; }

 private:
  static int WriteBlockStatic(FPDF_FILEWRITE* pThis,
                              const void* pData,
                              unsigned long size) {
    auto* self = static_cast<StdioFileWriter*>(pThis);
    if (!self || !self->fp_ || self->failed_) {
      return 0;
    }
    if (size == 0) {
      return 1;
    }
    if (fwrite(pData, 1, size, self->fp_) != size) {
      self->failed_ = true;
      return 0;
    }
    return 1;
  }

  FILE* const fp_;
  bool failed_ = false;
};

FILE* OpenOutputFile(FPDF_BYTESTRING file_path, bool append) {
  if (!file_path || file_path[0] == '\0') {
    return nullptr;
  }
#if BUILDFLAG(IS_WIN)
  WideString wpath = WideString::FromUTF8(ByteStringView(file_path));
  if (wpath.IsEmpty()) {
    return nullptr;
  }
  return _wfopen(wpath.c_str(), append ? L"ab" : L"wb");
#else
  return fopen(file_path, append ? "ab" : "wb");
#endif
}

bool CloseOutputFile(FILE* fp) {
  if (!fp) {
    return false;
  }
  const bool flush_ok = fflush(fp) == 0 && !ferror(fp);
  const bool close_ok = fclose(fp) == 0;
  return flush_ok && close_ok;
}

bool HashStreamRange(IFX_SeekableReadStream* file,
                     uint64_t offset,
                     uint64_t length,
                     EpdfHasher* hasher,
                     std::vector<uint8_t>* scratch) {
  uint64_t remaining = length;
  uint64_t cursor = offset;
  while (remaining > 0) {
    const size_t chunk =
        static_cast<size_t>(std::min<uint64_t>(remaining, scratch->size()));
    if (cursor >
        static_cast<uint64_t>(std::numeric_limits<FX_FILESIZE>::max())) {
      return false;
    }
    auto dst = pdfium::span(*scratch).first(chunk);
    if (!file->ReadBlockAtOffset(dst, static_cast<FX_FILESIZE>(cursor))) {
      return false;
    }
    hasher->Update(dst);
    cursor += chunk;
    remaining -= chunk;
  }
  return true;
}

// A caller's FPDF_FILEACCESS whose bytes the caller promises to keep valid
// for the life of every document that reads them (see
// EPDFBaidu_LoadCustomDocumentRetained()), so streams parsed from it may stay
// views over it rather than copies.
class RetainedCustomAccess final : public IFX_SeekableReadStream {
 public:
  CONSTRUCT_VIA_MAKE_RETAIN;

  FX_FILESIZE GetSize() override {
    return static_cast<FX_FILESIZE>(file_access_.m_FileLen);
  }
  bool ReadBlockAtOffset(pdfium::span<uint8_t> buffer,
                         FX_FILESIZE offset) override {
    if (buffer.empty() || offset < 0 ||
        !pdfium::IsValueInRangeForNumericType<FX_FILESIZE>(buffer.size())) {
      return false;
    }
    FX_SAFE_FILESIZE new_pos = buffer.size();
    new_pos += offset;
    return new_pos.IsValid() && new_pos.ValueOrDie() <= GetSize() &&
           file_access_.m_GetBlock(
               file_access_.m_Param,
               pdfium::checked_cast<unsigned long>(offset), buffer.data(),
               pdfium::checked_cast<unsigned long>(buffer.size()));
  }
  bool IsSelfContained() const override { return true; }

 private:
  explicit RetainedCustomAccess(FPDF_FILEACCESS* file_access)
      : file_access_(*file_access) {}
  ~RetainedCustomAccess() override = default;

  FPDF_FILEACCESS file_access_;
};

}  // namespace

FPDF_EXPORT EPDF_BASE_DOCUMENT FPDF_CALLCONV
EPDFBaidu_LoadBaseDocumentFromPath(FPDF_BYTESTRING file_path,
                                   FPDF_BYTESTRING password) {
  if (!file_path || file_path[0] == '\0') {
    ProcessParseError(CPDF_Parser::FILE_ERROR);
    return nullptr;
  }

  RetainPtr<CFX_FileAccessStream> file_access =
      CFX_FileAccessStream::CreateFromFilename(file_path);
  if (!file_access) {
    ProcessParseError(CPDF_Parser::FILE_ERROR);
    return nullptr;
  }

  RetainPtr<CPDF_BaseDocument> base = pdfium::MakeRetain<CPDF_BaseDocument>();
  CPDF_Parser::Error error =
      base->LoadBaseDoc(std::move(file_access), password);
  if (error != CPDF_Parser::SUCCESS) {
    ProcessParseError(error);
    return nullptr;
  }

  return reinterpret_cast<EPDF_BASE_DOCUMENT>(base.Leak());
}

FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_SaveAsCopyToPathEx(FPDF_DOCUMENT document,
                             FPDF_BYTESTRING file_path,
                             FPDF_DWORD flags,
                             int* out_status) {
  if (out_status) {
    *out_status = static_cast<int>(EPDFSaveStatus_kFailed);
  }
  FILE* fp = OpenOutputFile(file_path, /*append=*/false);
  if (!fp) {
    return false;
  }

  StdioFileWriter writer(fp);
  EPDFSaveStatus status = EPDFSaveStatus_kFailed;
  const bool save_ok = EPDF_SaveAsCopyEx(document, &writer, flags, &status);
  const bool io_ok = !writer.failed() && CloseOutputFile(fp);
  if (out_status) {
    *out_status = static_cast<int>(
        (save_ok && io_ok) ? status : EPDFSaveStatus_kFailed);
  }
  return save_ok && io_ok;
}

FPDF_EXPORT EPDF_BASE_DOCUMENT FPDF_CALLCONV
EPDFBaidu_LoadBaseDocumentRetained(FPDF_FILEACCESS* file_access,
                                   FPDF_BYTESTRING password) {
  if (!file_access || !file_access->m_GetBlock) {
    ProcessParseError(CPDF_Parser::FILE_ERROR);
    return nullptr;
  }
  RetainPtr<CPDF_BaseDocument> base = pdfium::MakeRetain<CPDF_BaseDocument>();
  CPDF_Parser::Error error = base->LoadBaseDoc(
      pdfium::MakeRetain<RetainedCustomAccess>(file_access), password);
  if (error != CPDF_Parser::SUCCESS) {
    ProcessParseError(error);
    return nullptr;
  }
  return reinterpret_cast<EPDF_BASE_DOCUMENT>(base.Leak());
}

FPDF_EXPORT FPDF_DOCUMENT FPDF_CALLCONV
EPDFBaidu_LoadCustomDocumentRetained(FPDF_FILEACCESS* file_access,
                                     FPDF_BYTESTRING password) {
  if (!file_access || !file_access->m_GetBlock) {
    ProcessParseError(CPDF_Parser::FILE_ERROR);
    return nullptr;
  }
  auto document =
      std::make_unique<CPDF_Document>(std::make_unique<CPDF_DocRenderData>(),
                                      std::make_unique<CPDF_DocPageData>());
  CPDF_Parser::Error error = document->LoadDoc(
      pdfium::MakeRetain<RetainedCustomAccess>(file_access), password);
  if (error != CPDF_Parser::SUCCESS) {
    ProcessParseError(error);
    return nullptr;
  }
  return FPDFDocumentFromCPDFDocument(document.release());
}

FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_SaveLayerArtifactToPathEx(FPDF_DOCUMENT layer,
                                    FPDF_BYTESTRING file_path,
                                    int* out_status,
                                    FPDF_BOOL* out_changed_since_load) {
  if (out_status) {
    *out_status = static_cast<int>(EPDFLayerSaveStatus_kSaveFailed);
  }
  if (out_changed_since_load) {
    *out_changed_since_load = false;
  }

  FILE* fp = OpenOutputFile(file_path, /*append=*/false);
  if (!fp) {
    return false;
  }

  StdioFileWriter writer(fp);
  EPDFLayerSaveStatus status = EPDFLayerSaveStatus_kSaveFailed;
  FPDF_BOOL changed = false;
  const bool save_ok =
      EPDFLayer_SaveLayerArtifactEx(layer, &writer, &status, &changed);
  const bool io_ok = !writer.failed() && CloseOutputFile(fp);
  if (out_status) {
    *out_status = static_cast<int>(
        (save_ok && io_ok) ? status : EPDFLayerSaveStatus_kSaveFailed);
  }
  if (out_changed_since_load) {
    *out_changed_since_load = (save_ok && io_ok) ? changed : false;
  }
  return save_ok && io_ok;
}

FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_SaveLayerDeltaToPathEx(FPDF_DOCUMENT layer,
                                 FPDF_BYTESTRING file_path,
                                 FPDF_BOOL append,
                                 int* out_status,
                                 FPDF_BOOL* out_changed_since_load) {
  if (out_status) {
    *out_status = static_cast<int>(EPDFLayerSaveStatus_kSaveFailed);
  }
  if (out_changed_since_load) {
    *out_changed_since_load = false;
  }

  FILE* fp = OpenOutputFile(file_path, /*append=*/!!append);
  if (!fp) {
    return false;
  }

  StdioFileWriter writer(fp);
  EPDFLayerSaveStatus status = EPDFLayerSaveStatus_kSaveFailed;
  FPDF_BOOL changed = false;
  const bool save_ok =
      EPDFLayer_SaveDeltaEx(layer, &writer, &status, &changed);
  const bool io_ok = !writer.failed() && CloseOutputFile(fp);
  if (out_status) {
    *out_status = static_cast<int>(
        (save_ok && io_ok) ? status : EPDFLayerSaveStatus_kSaveFailed);
  }
  if (out_changed_since_load) {
    *out_changed_since_load = (save_ok && io_ok) ? changed : false;
  }
  return save_ok && io_ok;
}

FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_SigDigestPathRange(FPDF_BYTESTRING file_path,
                             const uint64_t* range,
                             int algorithm,
                             void* out_digest,
                             unsigned long* inout_len) {
  if (!file_path || file_path[0] == '\0' || !range || !inout_len) {
    return false;
  }

  std::optional<size_t> digest_size = EpdfHasher::DigestSize(algorithm);
  if (!digest_size.has_value()) {
    return false;
  }
  if (!out_digest || *inout_len < digest_size.value()) {
    *inout_len = static_cast<unsigned long>(digest_size.value());
    return false;
  }

  RetainPtr<CFX_FileAccessStream> file =
      CFX_FileAccessStream::CreateFromFilename(file_path);
  if (!file) {
    return false;
  }

  const FX_FILESIZE signed_size = file->GetSize();
  if (signed_size < 0) {
    return false;
  }
  const uint64_t file_size = static_cast<uint64_t>(signed_size);

  // SAFETY: caller provides four slots [offset1, length1, offset2, length2].
  auto r = UNSAFE_BUFFERS(pdfium::span(range, 4u));
  if (r[1] > file_size || r[0] > file_size - r[1] || r[3] > file_size ||
      r[2] > file_size - r[3] || r[0] + r[1] > r[2]) {
    return false;
  }

  EpdfHasher hasher(algorithm);
  std::vector<uint8_t> scratch(kDigestChunkSize);
  if (!HashStreamRange(file.Get(), r[0], r[1], &hasher, &scratch) ||
      !HashStreamRange(file.Get(), r[2], r[3], &hasher, &scratch)) {
    return false;
  }

  // SAFETY: capacity >= digest_size checked above.
  hasher.Finish(UNSAFE_BUFFERS(
      pdfium::span(static_cast<uint8_t*>(out_digest), digest_size.value())));
  *inout_len = static_cast<unsigned long>(digest_size.value());
  return true;
}
