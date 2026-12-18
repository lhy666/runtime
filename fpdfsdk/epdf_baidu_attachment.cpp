// Copyright 2026 Baidu Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "public/epdf_baidu_attachment.h"

#include <stdio.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

// EmbedPDF(baidu-large-attachment-64bit): stdio/file helpers for O(1) path APIs.
#include "build/build_config.h"
#include "constants/stream_dict_common.h"
#include "core/fdrm/fx_crypt.h"
#include "core/fdrm/fx_crypt_sha.h"
#include "core/fpdfapi/parser/cpdf_dictionary.h"
#include "core/fpdfapi/parser/cpdf_document.h"
#include "core/fpdfapi/parser/cpdf_document_view_scope.h"
#include "core/fpdfapi/parser/cpdf_name.h"
#include "core/fpdfapi/parser/cpdf_number.h"
#include "core/fpdfapi/parser/cpdf_reference.h"
#include "core/fpdfapi/parser/cpdf_stream.h"
#include "core/fpdfapi/parser/cpdf_stream_acc.h"
#include "core/fpdfapi/parser/cpdf_string.h"
#include "core/fpdfapi/parser/fpdf_parser_decode.h"
#include "core/fpdfdoc/cpdf_filespec.h"
#include "core/fxcodec/flate/flatemodule.h"
// EmbedPDF(baidu-large-attachment-64bit): path/stream headers for O(1) I/O.
#include "core/fxcrt/bytestring.h"
#include "core/fxcrt/cfx_datetime.h"
#include "core/fxcrt/cfx_fileaccess_stream.h"
#include "core/fxcrt/compiler_specific.h"
#include "core/fxcrt/data_vector.h"
#include "core/fxcrt/fx_stream.h"
#include "core/fxcrt/numerics/safe_conversions.h"
#include "core/fxcrt/span.h"
#include "core/fxcrt/unowned_ptr.h"
#include "core/fxcrt/widestring.h"
#include "fpdfsdk/cpdfsdk_helpers.h"

#if !BUILDFLAG(IS_WIN)
#include <unistd.h>
#endif

// EmbedPDF(baidu-large-attachment-64bit): use the desktop digest providers.
#if BUILDFLAG(IS_MAC)
#include <CommonCrypto/CommonDigest.h>
#include <fcntl.h>
#include <sys/clonefile.h>
#include <sys/stat.h>
#elif BUILDFLAG(IS_WIN)
#include <windows.h>

#include <bcrypt.h>
#endif

namespace {

enum class StreamReadMode {
  kUnfiltered,
  kSingleFlate,
  kGeneric,
};

StreamReadMode ClassifyReadMode(const CPDF_Stream* stream) {
  std::optional<DecoderArray> decoders = GetDecoderArray(stream->GetDict());
  if (!decoders.has_value()) {
    return StreamReadMode::kGeneric;
  }
  if (decoders->empty()) {
    return StreamReadMode::kUnfiltered;
  }
  if (decoders->size() != 1) {
    return StreamReadMode::kGeneric;
  }
  const ByteString& name = (*decoders)[0].first;
  if (name != "FlateDecode" && name != "Fl") {
    return StreamReadMode::kGeneric;
  }
  RetainPtr<const CPDF_Dictionary> param = ToDictionary((*decoders)[0].second);
  if (param && param->GetIntegerFor("Predictor", 1) > 1) {
    return StreamReadMode::kGeneric;
  }
  return StreamReadMode::kSingleFlate;
}

// EmbedPDF(baidu-large-attachment-64bit): path-streaming helpers, adaptive Flate
// sampling, slab-backed writer, and RAII self-deleting temp file stream.
constexpr int kPathStatusSuccess = 0;
constexpr int kPathStatusNoFileStream = 1;
constexpr int kPathStatusCodecFailed = 2;
constexpr int kPathStatusLimitExceeded = 3;
constexpr int kPathStatusIoFailed = 4;

constexpr size_t kWriterSlabBytes = 256 * 1024;
constexpr size_t kAdaptiveSampleBytes = 256 * 1024;
constexpr size_t kPathIngestChunkBytes = 1024 * 1024;
constexpr size_t kPathExtractChunkBytes = 256 * 1024;

// EmbedPDF(baidu-large-attachment-64bit): use the same streaming digest for
// ingest, extraction and the history guard. Only fixed-size chunks enter here.
class AttachmentSha256 {
 public:
  AttachmentSha256() {
#if BUILDFLAG(IS_MAC)
    CC_SHA256_Init(&context_);
#elif BUILDFLAG(IS_WIN)
    if (!BCRYPT_SUCCESS(BCryptCreateHash(BCRYPT_SHA256_ALG_HANDLE, &hash_,
                                         nullptr, 0, nullptr, 0, 0))) {
      hash_ = nullptr;
      CryptSha256Start(&context_);
    }
#else
    CryptSha256Start(&context_);
#endif
  }

  AttachmentSha256(const AttachmentSha256&) = delete;
  AttachmentSha256& operator=(const AttachmentSha256&) = delete;

  ~AttachmentSha256() {
#if BUILDFLAG(IS_WIN)
    if (hash_) {
      BCryptDestroyHash(hash_);
    }
#endif
  }

  bool Update(pdfium::span<const uint8_t> bytes) {
#if BUILDFLAG(IS_MAC)
    return CC_SHA256_Update(&context_, bytes.data(),
                            pdfium::checked_cast<CC_LONG>(bytes.size())) == 1;
#else
#if BUILDFLAG(IS_WIN)
    if (hash_) {
      return BCRYPT_SUCCESS(BCryptHashData(
          hash_, const_cast<PUCHAR>(bytes.data()),
          pdfium::checked_cast<ULONG>(bytes.size()), 0));
    }
#endif
    CryptSha256Update(&context_, bytes);
    return true;
#endif
  }

  bool Finish(std::array<uint8_t, 32>& digest) {
#if BUILDFLAG(IS_MAC)
    return CC_SHA256_Final(digest.data(), &context_) == 1;
#else
#if BUILDFLAG(IS_WIN)
    if (hash_) {
      return BCRYPT_SUCCESS(BCryptFinishHash(
          hash_, digest.data(), pdfium::checked_cast<ULONG>(digest.size()), 0));
    }
#endif
    CryptSha256Finish(&context_, digest);
    return true;
#endif
  }

 private:
#if BUILDFLAG(IS_MAC)
  CC_SHA256_CTX context_ = {};
#else
  CryptSha2Context context_ = {};
#if BUILDFLAG(IS_WIN)
  BCRYPT_HASH_HANDLE hash_ = nullptr;
#endif
#endif
};

FILE* OpenBinaryFile(const char* utf8_path, const char* mode) {
  if (!utf8_path || utf8_path[0] == '\0') {
    return nullptr;
  }
#if BUILDFLAG(IS_WIN)
  WideString wpath = WideString::FromUTF8(ByteStringView(utf8_path));
  WideString wmode = WideString::FromUTF8(ByteStringView(mode));
  if (wpath.IsEmpty() || wmode.IsEmpty()) {
    return nullptr;
  }
  return _wfopen(wpath.c_str(), wmode.c_str());
#else
  return fopen(utf8_path, mode);
#endif
}

void UnlinkUtf8File(const char* utf8_path) {
  if (!utf8_path || utf8_path[0] == '\0') {
    return;
  }
#if BUILDFLAG(IS_WIN)
  WideString wpath = WideString::FromUTF8(ByteStringView(utf8_path));
  if (!wpath.IsEmpty()) {
    _wunlink(wpath.c_str());
  }
#else
  unlink(utf8_path);
#endif
}

bool CloseOutputStream(FILE* fp) {
  if (!fp) {
    return false;
  }
  const bool flush_ok = fflush(fp) == 0 && !ferror(fp);
  const bool close_ok = fclose(fp) == 0;
  return flush_ok && close_ok;
}

// EmbedPDF(baidu-large-attachment-64bit): clone the open file, not its path.
// A cross-volume source or a filesystem without clones uses the copy loop.
FILE* TryOpenAttachmentClone(FILE* source, const char* temp_path) {
#if BUILDFLAG(IS_MAC)
  struct stat info = {};
  if (fstat(fileno(source), &info) != 0 || !S_ISREG(info.st_mode) ||
      info.st_size < 8 * 1024 * 1024 || !(info.st_mode & S_IRUSR) ||
      (info.st_flags & (UF_IMMUTABLE | SF_IMMUTABLE | UF_APPEND | SF_APPEND)) ||
      fclonefileat(fileno(source), AT_FDCWD, temp_path, CLONE_NOOWNERCOPY) != 0) {
    return nullptr;
  }
  FILE* snapshot = OpenBinaryFile(temp_path, "rb");
  if (!snapshot) {
    UnlinkUtf8File(temp_path);
  }
  return snapshot;
#else
  return nullptr;
#endif
}

void WriteSha256Hex(const std::array<uint8_t, 32>& digest,
                    char* out_sha256_hex,
                    unsigned long sha256_cap) {
  if (!out_sha256_hex || sha256_cap < 65) {
    return;
  }
  static constexpr char kHex[] = "0123456789abcdef";
  auto out = UNSAFE_BUFFERS(
      pdfium::span(out_sha256_hex, static_cast<size_t>(sha256_cap)));
  for (size_t i = 0; i < 32; ++i) {
    out[i * 2] = kHex[digest[i] >> 4];
    out[i * 2 + 1] = kHex[digest[i] & 0x0f];
  }
  out[64] = '\0';
}

RetainPtr<CPDF_Number> MakeSizeNumber(uint64_t value) {
  if (value <= static_cast<uint64_t>(std::numeric_limits<int>::max())) {
    return pdfium::MakeRetain<CPDF_Number>(static_cast<int>(value));
  }
  // EmbedPDF(baidu-large-attachment-64bit): preserve exact 64-bit integer
  // sizes above INT_MAX instead of degrading to 32-bit float.
  if (value <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
    return CPDF_Number::FromInt64(static_cast<int64_t>(value));
  }
  return pdfium::MakeRetain<CPDF_Number>(static_cast<float>(value));
}

// Self-contained file stream over a session-owned temporary file. Closes the
// OS handle before unlinking so temp files are reclaimed on Windows and POSIX
// whenever the owning CPDF_Stream / layer / aborted transaction drops.
class SelfDeletingFileStream final : public IFX_SeekableReadStream {
 public:
  CONSTRUCT_VIA_MAKE_RETAIN;

  FX_FILESIZE GetSize() override { return stream_ ? stream_->GetSize() : 0; }

  bool IsSelfContained() const override { return true; }

  IFX_SeekableReadStream* GetUnderlyingStream() override { return this; }

  bool ReadBlockAtOffset(pdfium::span<uint8_t> buffer,
                         FX_FILESIZE offset) override {
    if (buffer.empty()) {
      return offset >= 0 && offset <= GetSize();
    }
    return stream_ && stream_->ReadBlockAtOffset(buffer, offset);
  }

 private:
  SelfDeletingFileStream(RetainPtr<CFX_FileAccessStream> stream,
                         ByteString temp_path)
      : stream_(std::move(stream)), temp_path_(std::move(temp_path)) {}

  ~SelfDeletingFileStream() override {
    stream_.Reset();
    UnlinkUtf8File(temp_path_.c_str());
  }

  RetainPtr<CFX_FileAccessStream> stream_;
  ByteString temp_path_;
};

RetainPtr<CPDF_Dictionary> BuildEmbeddedFileStreamDict(
    CPDF_Document* doc,
    uint64_t total_input,
    const std::array<uint8_t, 16>& md5_digest,
    bool flate_encoded) {
  auto stream_dict = doc->New<CPDF_Dictionary>();
  stream_dict->SetNewFor<CPDF_Name>("Type", "EmbeddedFile");
  if (flate_encoded) {
    stream_dict->SetNewFor<CPDF_Name>("Filter", "FlateDecode");
  }
  stream_dict->SetFor(pdfium::stream::kDL, MakeSizeNumber(total_input));

  auto params = stream_dict->SetNewFor<CPDF_Dictionary>("Params");
  params->SetFor("Size", MakeSizeNumber(total_input));
  CFX_DateTime now = CFX_DateTime::Now();
  params->SetNewFor<CPDF_String>(
      "CreationDate",
      ByteString::Format("D:%d%02d%02d%02d%02d%02d", now.GetYear(),
                         now.GetMonth(), now.GetDay(), now.GetHour(),
                         now.GetMinute(), now.GetSecond()));
  params->SetNewFor<CPDF_String>("CheckSum", md5_digest,
                                 CPDF_String::DataType::kIsHex);
  return stream_dict;
}

bool ShouldCompressSample(pdfium::span<const uint8_t> sample) {
  if (sample.empty()) {
    return false;
  }
  fxcodec::StreamingFlateDeflater trial;
  if (!trial.IsValid()) {
    return true;
  }
  size_t compressed_bytes = 0;
  auto count_sink = [&compressed_bytes](pdfium::span<const uint8_t> out) {
    compressed_bytes += out.size();
    return true;
  };
  if (!trial.DeflateChunk(sample, count_sink) || !trial.Finish(count_sink)) {
    return true;
  }
  // Require at least 5% size savings to pay Flate CPU cost on large attachments.
  return compressed_bytes < sample.size() - (sample.size() / 20);
}

RetainPtr<CPDF_Dictionary> PromoteFileSpecDictionary(CPDF_Document* doc,
                                                     CPDF_Object* file) {
  if (!doc || !file || !file->IsWritable() || !file->IsDictionary()) {
    return nullptr;
  }
  if (file->GetObjNum() != 0) {
    RetainPtr<CPDF_Object> promoted =
        doc->GetMutableIndirectObject(file->GetObjNum());
    return ToDictionary(std::move(promoted));
  }
  return pdfium::WrapRetain(file->AsMutableDictionary());
}

struct AttachmentStreamReader {
  RetainPtr<const CPDF_Stream> stream;
  StreamReadMode mode = StreamReadMode::kUnfiltered;
  size_t raw_size = 0;
  size_t offset = 0;
  std::unique_ptr<fxcodec::StreamingFlateInflater> inflater;
  RetainPtr<CPDF_StreamAcc> generic_acc;
};

struct AttachmentStreamWriter {
  UnownedPtr<CPDF_Document> doc;
  RetainPtr<CPDF_Dictionary> file_spec;
  CryptMd5Context md5 = {};
  CryptSha2Context sha256 = {};
  std::unique_ptr<fxcodec::StreamingFlateDeflater> deflater;
  // EmbedPDF(baidu-large-attachment-64bit): slab-backed writer storage avoids
  // 2x DataVector reallocation spikes in wasm32 4 GiB heaps.
  std::vector<DataVector<uint8_t>> compressed_slabs;
  size_t total_compressed = 0;
  uint64_t total_input = 0;
  bool failed = false;

  bool AppendCompressed(pdfium::span<const uint8_t> chunk) {
    size_t offset = 0;
    while (offset < chunk.size()) {
      if (compressed_slabs.empty() ||
          compressed_slabs.back().size() >= kWriterSlabBytes) {
        DataVector<uint8_t> slab;
        slab.reserve(kWriterSlabBytes);
        compressed_slabs.push_back(std::move(slab));
      }
      DataVector<uint8_t>& tail = compressed_slabs.back();
      const size_t avail = kWriterSlabBytes - tail.size();
      const size_t take = std::min(avail, chunk.size() - offset);
      tail.insert(tail.end(), chunk.begin() + offset,
                  chunk.begin() + offset + take);
      offset += take;
      total_compressed += take;
    }
    return true;
  }
};

}  // namespace

FPDF_EXPORT void* FPDF_CALLCONV
EPDFBaidu_AttachmentOpenReader(FPDF_ATTACHMENT attachment) {
  CPDF_Object* file = CPDFObjectFromFPDFAttachment(attachment);
  if (!file) {
    return nullptr;
  }
  CPDF_FileSpec spec(pdfium::WrapRetain(file));
  RetainPtr<const CPDF_Stream> file_stream = spec.GetFileStream();
  if (!file_stream) {
    return nullptr;
  }

  auto reader = std::make_unique<AttachmentStreamReader>();
  reader->stream = file_stream;
  reader->mode = ClassifyReadMode(file_stream.Get());
  reader->raw_size = file_stream->GetRawSize();

  if (reader->mode == StreamReadMode::kSingleFlate) {
    AttachmentStreamReader* raw_ptr = reader.get();
    reader->inflater = std::make_unique<fxcodec::StreamingFlateInflater>(
        [raw_ptr](pdfium::span<uint8_t> out) -> size_t {
          if (raw_ptr->offset >= raw_ptr->raw_size) {
            return 0;
          }
          const size_t avail = raw_ptr->raw_size - raw_ptr->offset;
          const size_t to_read = std::min(avail, out.size());
          if (to_read == 0) {
            return 0;
          }
          if (!raw_ptr->stream->ReadRawBlock(
                  out.first(to_read),
                  static_cast<FX_FILESIZE>(raw_ptr->offset))) {
            return 0;
          }
          raw_ptr->offset += to_read;
          return to_read;
        });
    if (!reader->inflater->IsValid()) {
      return nullptr;
    }
  } else if (reader->mode == StreamReadMode::kGeneric) {
    reader->generic_acc = pdfium::MakeRetain<CPDF_StreamAcc>(file_stream);
    reader->generic_acc->LoadAllDataFiltered();
  }
  return reader.release();
}

FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_AttachmentReadChunk(void* reader_ptr,
                              void* out_buf,
                              unsigned long cap,
                              unsigned long* out_read,
                              FPDF_BOOL* out_eof) {
  if (out_read) {
    *out_read = 0;
  }
  if (out_eof) {
    *out_eof = 0;
  }
  auto* reader = static_cast<AttachmentStreamReader*>(reader_ptr);
  if (!reader || !out_read || !out_eof || (!out_buf && cap > 0)) {
    return 0;
  }

  auto dest = UNSAFE_BUFFERS(pdfium::span(
      static_cast<uint8_t*>(out_buf), static_cast<size_t>(cap)));

  if (reader->mode == StreamReadMode::kSingleFlate) {
    size_t read = 0;
    bool eof = false;
    if (!reader->inflater->ReadChunk(dest, &read, &eof)) {
      return 0;
    }
    *out_read = pdfium::checked_cast<unsigned long>(read);
    *out_eof = eof ? 1 : 0;
    return 1;
  }

  if (reader->mode == StreamReadMode::kUnfiltered) {
    if (reader->offset >= reader->raw_size) {
      *out_read = 0;
      *out_eof = 1;
      return 1;
    }
    const size_t avail = reader->raw_size - reader->offset;
    const size_t to_read = std::min(avail, dest.size());
    if (to_read > 0 &&
        !reader->stream->ReadRawBlock(dest.first(to_read),
                                      static_cast<FX_FILESIZE>(reader->offset))) {
      return 0;
    }
    reader->offset += to_read;
    *out_read = pdfium::checked_cast<unsigned long>(to_read);
    *out_eof = (reader->offset >= reader->raw_size) ? 1 : 0;
    return 1;
  }

  // Generic filtered fallback.
  pdfium::span<const uint8_t> span = reader->generic_acc->GetSpan();
  if (reader->offset >= span.size()) {
    *out_read = 0;
    *out_eof = 1;
    return 1;
  }
  const size_t avail = span.size() - reader->offset;
  const size_t to_read = std::min(avail, dest.size());
  if (to_read > 0) {
    std::memcpy(dest.data(), span.data() + reader->offset, to_read);
    reader->offset += to_read;
  }
  *out_read = pdfium::checked_cast<unsigned long>(to_read);
  *out_eof = (reader->offset >= span.size()) ? 1 : 0;
  return 1;
}

FPDF_EXPORT void FPDF_CALLCONV
EPDFBaidu_AttachmentCloseReader(void* reader_ptr) {
  delete static_cast<AttachmentStreamReader*>(reader_ptr);
}

FPDF_EXPORT void* FPDF_CALLCONV
EPDFBaidu_AttachmentBeginWrite(FPDF_DOCUMENT document,
                               FPDF_ATTACHMENT attachment) {
  ScopedFPDFDocumentView view(document);
  CPDF_Document* doc = view.Get();
  // EmbedPDF(baidu-large-attachment-64bit): promote via shared helper.
  CPDF_Object* file = CPDFObjectFromFPDFAttachment(attachment);
  RetainPtr<CPDF_Dictionary> spec_dict = PromoteFileSpecDictionary(doc, file);
  if (!spec_dict) {
    return nullptr;
  }

  auto writer = std::make_unique<AttachmentStreamWriter>();
  writer->doc = doc;
  writer->file_spec = std::move(spec_dict);
  writer->md5 = CryptMd5Start();
  CryptSha256Start(&writer->sha256);
  writer->deflater = std::make_unique<fxcodec::StreamingFlateDeflater>();
  if (!writer->deflater->IsValid()) {
    return nullptr;
  }
  return writer.release();
}

FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_AttachmentWriteChunk(void* writer_ptr,
                               const void* data,
                               unsigned long len) {
  auto* writer = static_cast<AttachmentStreamWriter*>(writer_ptr);
  if (!writer || writer->failed || (!data && len > 0)) {
    return 0;
  }
  if (len == 0) {
    return 1;
  }
  pdfium::span<const uint8_t> chunk = UNSAFE_BUFFERS(
      pdfium::span(static_cast<const uint8_t*>(data), static_cast<size_t>(len)));
  CryptMd5Update(&writer->md5, chunk);
  CryptSha256Update(&writer->sha256, chunk);
  writer->total_input += chunk.size();

  // EmbedPDF(baidu-large-attachment-64bit): append into 256 KiB slabs and
  // assemble exact final buffer once on FinishWrite.
  const bool ok = writer->deflater->DeflateChunk(
      chunk, [writer](pdfium::span<const uint8_t> compressed_chunk) {
        return writer->AppendCompressed(compressed_chunk);
      });
  if (!ok) {
    writer->failed = true;
    return 0;
  }
  return 1;
}

FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_AttachmentFinishWrite(void* writer_ptr,
                                char* out_sha256_hex,
                                unsigned long sha256_cap) {
  std::unique_ptr<AttachmentStreamWriter> writer(
      static_cast<AttachmentStreamWriter*>(writer_ptr));
  if (!writer || writer->failed) {
    return 0;
  }
  const bool finished = writer->deflater->Finish(
      [w = writer.get()](pdfium::span<const uint8_t> compressed_chunk) {
        // EmbedPDF(baidu-large-attachment-64bit): collect into 256 KiB slabs.
        return w->AppendCompressed(compressed_chunk);
      });
  if (!finished) {
    return 0;
  }

  std::array<uint8_t, 16> md5_digest = {};
  CryptMd5Finish(&writer->md5, md5_digest);
  std::array<uint8_t, 32> sha256_digest = {};
  CryptSha256Finish(&writer->sha256, sha256_digest);

  // EmbedPDF(baidu-large-attachment-64bit): assemble slabs into exact final
  // buffer once and release slabs progressively.
  DataVector<uint8_t> assembled(writer->total_compressed);
  size_t cursor = 0;
  for (auto& slab : writer->compressed_slabs) {
    if (!slab.empty()) {
      std::memcpy(assembled.data() + cursor, slab.data(), slab.size());
      cursor += slab.size();
      DataVector<uint8_t>().swap(slab);
    }
  }
  writer->compressed_slabs.clear();

  ScopedFPDFDocumentView view(FPDFDocumentFromCPDFDocument(writer->doc.get()));
  RetainPtr<CPDF_Dictionary> stream_dict = BuildEmbeddedFileStreamDict(
      writer->doc.get(), writer->total_input, md5_digest,
      /*flate_encoded=*/true);

  auto stream = writer->doc->NewIndirect<CPDF_Stream>(std::move(assembled),
                                                      std::move(stream_dict));
  auto ef_dict = writer->file_spec->SetNewFor<CPDF_Dictionary>("EF");
  ef_dict->SetNewFor<CPDF_Reference>("F", writer->doc.get(),
                                     stream->GetObjNum());

  // EmbedPDF(baidu-large-attachment-64bit): format SHA-256 hex digest.
  WriteSha256Hex(sha256_digest, out_sha256_hex, sha256_cap);
  return 1;
}

FPDF_EXPORT void FPDF_CALLCONV
EPDFBaidu_AttachmentAbortWrite(void* writer_ptr) {
  delete static_cast<AttachmentStreamWriter*>(writer_ptr);
}

FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_AttachmentGetSize64(FPDF_ATTACHMENT attachment, uint64_t* out_size) {
  if (!out_size) {
    return 0;
  }
  *out_size = 0;
  CPDF_Object* file = CPDFObjectFromFPDFAttachment(attachment);
  if (!file) {
    return 0;
  }
  // EmbedPDF(baidu-large-attachment-64bit): read 64-bit integer sizes via
  // PeekParamsDict/PeekFileStreamDict without loading stream payloads.
  auto read_size_obj = [](const CPDF_Object* val, uint64_t* out) -> bool {
    if (!val || !val->IsNumber()) {
      return false;
    }
    const int64_t iv = val->AsNumber()->GetInteger64();
    if (iv < 0) {
      return false;
    }
    *out = static_cast<uint64_t>(iv);
    return true;
  };
  CPDF_FileSpec spec(pdfium::WrapRetain(file));
  RetainPtr<const CPDF_Dictionary> params = spec.PeekParamsDict();
  if (params && read_size_obj(params->GetObjectFor("Size").Get(), out_size)) {
    return 1;
  }
  RetainPtr<const CPDF_Dictionary> stream_dict = spec.PeekFileStreamDict();
  if (stream_dict &&
      read_size_obj(stream_dict->GetObjectFor(pdfium::stream::kDL).Get(),
                    out_size)) {
    return 1;
  }
  return 0;
}

// EmbedPDF(baidu-large-attachment-64bit): path ingest, extract, and SHA-256.
FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_AttachmentWriteFromPath(FPDF_DOCUMENT document,
                                  FPDF_ATTACHMENT attachment,
                                  FPDF_BYTESTRING src_utf8_path,
                                  FPDF_BYTESTRING temp_utf8_path,
                                  char* out_sha256_hex,
                                  unsigned long sha256_cap,
                                  int* out_status) {
  if (out_status) {
    *out_status = kPathStatusNoFileStream;
  }
  ScopedFPDFDocumentView view(document);
  CPDF_Document* doc = view.Get();
  RetainPtr<CPDF_Dictionary> spec_dict =
      PromoteFileSpecDictionary(doc, CPDFObjectFromFPDFAttachment(attachment));
  if (!spec_dict || !src_utf8_path || src_utf8_path[0] == '\0' ||
      !temp_utf8_path || temp_utf8_path[0] == '\0') {
    return 0;
  }

  FILE* src_fp = OpenBinaryFile(src_utf8_path, "rb");
  if (!src_fp) {
    if (out_status) {
      *out_status = kPathStatusIoFailed;
    }
    return 0;
  }

  DataVector<uint8_t> buffer(kPathIngestChunkBytes);
  const size_t first_read =
      fread(buffer.data(), 1, kAdaptiveSampleBytes, src_fp);
  if (first_read == 0 && ferror(src_fp)) {
    fclose(src_fp);
    if (out_status) {
      *out_status = kPathStatusIoFailed;
    }
    return 0;
  }

  CryptMd5Context md5 = CryptMd5Start();
  AttachmentSha256 sha256;

  if (first_read == 0) {
    fclose(src_fp);
    std::array<uint8_t, 16> md5_digest = {};
    CryptMd5Finish(&md5, md5_digest);
    std::array<uint8_t, 32> sha256_digest = {};
    if (!sha256.Finish(sha256_digest)) {
      if (out_status) {
        *out_status = kPathStatusCodecFailed;
      }
      return 0;
    }
    RetainPtr<CPDF_Dictionary> stream_dict = BuildEmbeddedFileStreamDict(
        doc, /*total_input=*/0, md5_digest, /*flate_encoded=*/false);
    auto stream = doc->NewIndirect<CPDF_Stream>(DataVector<uint8_t>(),
                                                std::move(stream_dict));
    auto ef_dict = spec_dict->SetNewFor<CPDF_Dictionary>("EF");
    ef_dict->SetNewFor<CPDF_Reference>("F", doc, stream->GetObjNum());
    WriteSha256Hex(sha256_digest, out_sha256_hex, sha256_cap);
    if (out_status) {
      *out_status = kPathStatusSuccess;
    }
    return 1;
  }

  auto first_sample = pdfium::span(buffer).first(first_read);
  const bool use_flate = ShouldCompressSample(first_sample);
  FILE* snapshot = use_flate ? nullptr : TryOpenAttachmentClone(src_fp, temp_utf8_path);
  const bool cloned = snapshot != nullptr;
  FILE* temp_fp = nullptr;
  if (cloned) {
    // EmbedPDF(baidu-large-attachment-64bit): hash the snapshot from byte zero;
    // the original may have changed between sampling and cloning.
    fclose(src_fp);
    src_fp = snapshot;
  } else {
    temp_fp = OpenBinaryFile(temp_utf8_path, "wb");
  }
  if (!cloned && !temp_fp) {
    fclose(src_fp);
    if (out_status) {
      *out_status = kPathStatusIoFailed;
    }
    return 0;
  }

  bool write_failed = false;
  bool codec_failed = false;
  std::unique_ptr<fxcodec::StreamingFlateDeflater> deflater;
  auto write_temp_sink = [temp_fp,
                          &write_failed](pdfium::span<const uint8_t> out) {
    if (out.empty()) {
      return true;
    }
    if (fwrite(out.data(), 1, out.size(), temp_fp) != out.size()) {
      write_failed = true;
      return false;
    }
    return true;
  };

  if (use_flate) {
    deflater = std::make_unique<fxcodec::StreamingFlateDeflater>();
    codec_failed = !deflater->IsValid();
  }

  uint64_t total_input = 0;
  bool sample_pending = !cloned;
  while (!write_failed && !codec_failed) {
    const bool sampled = std::exchange(sample_pending, false);
    const size_t got =
        sampled ? first_read : fread(buffer.data(), 1, buffer.size(), src_fp);
    if (got > 0) {
      auto slice = pdfium::span(buffer).first(got);
      CryptMd5Update(&md5, slice);
      if (!sha256.Update(slice)) {
        codec_failed = true;
        break;
      }
      total_input += got;
      if (use_flate) {
        if (!deflater->DeflateChunk(slice, write_temp_sink)) {
          codec_failed = !write_failed;
        }
      } else if (!cloned) {
        write_temp_sink(slice);
      }
    }
    if (!sampled && got < buffer.size()) {
      if (ferror(src_fp)) {
        write_failed = true;
      }
      break;
    }
  }

  if (!write_failed && !codec_failed && use_flate) {
    if (!deflater->Finish(write_temp_sink)) {
      codec_failed = !write_failed;
    }
  }

  fclose(src_fp);
  if (temp_fp && !CloseOutputStream(temp_fp)) {
    write_failed = true;
  }
  std::array<uint8_t, 32> sha256_digest = {};
  if (!write_failed && !codec_failed && !sha256.Finish(sha256_digest)) {
    codec_failed = true;
  }

  if (write_failed || codec_failed) {
    UnlinkUtf8File(temp_utf8_path);
    if (out_status) {
      *out_status = write_failed ? kPathStatusIoFailed : kPathStatusCodecFailed;
    }
    return 0;
  }

  RetainPtr<CFX_FileAccessStream> temp_access =
      CFX_FileAccessStream::CreateFromFilename(temp_utf8_path);
  if (!temp_access || total_input == 0 ||
      (cloned && static_cast<uint64_t>(temp_access->GetSize()) != total_input)) {
    temp_access.Reset();
    UnlinkUtf8File(temp_utf8_path);
    if (out_status) {
      *out_status = kPathStatusIoFailed;
    }
    return 0;
  }
  auto temp_stream = pdfium::MakeRetain<SelfDeletingFileStream>(
      std::move(temp_access), ByteString(temp_utf8_path));

  std::array<uint8_t, 16> md5_digest = {};
  CryptMd5Finish(&md5, md5_digest);

  RetainPtr<CPDF_Dictionary> stream_dict = BuildEmbeddedFileStreamDict(
      doc, total_input, md5_digest, /*flate_encoded=*/use_flate);
  auto stream = doc->NewIndirect<CPDF_Stream>(std::move(temp_stream),
                                              std::move(stream_dict));
  if (!use_flate) {
    stream->set_passthrough_unfiltered(true);
  }
  auto ef_dict = spec_dict->SetNewFor<CPDF_Dictionary>("EF");
  ef_dict->SetNewFor<CPDF_Reference>("F", doc, stream->GetObjNum());

  WriteSha256Hex(sha256_digest, out_sha256_hex, sha256_cap);
  if (out_status) {
    *out_status = kPathStatusSuccess;
  }
  return 1;
}

FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_AttachmentExtractToPath64(FPDF_ATTACHMENT attachment,
                                    FPDF_BYTESTRING dst_utf8_path,
                                    uint64_t max_decoded_bytes,
                                    uint64_t* out_size,
                                    char* out_sha256_hex,
                                    unsigned long sha256_cap,
                                    int* out_status) {
  if (out_size) {
    *out_size = 0;
  }
  if (out_status) {
    *out_status = kPathStatusNoFileStream;
  }
  if (!dst_utf8_path || dst_utf8_path[0] == '\0') {
    return 0;
  }

  void* reader_ptr = EPDFBaidu_AttachmentOpenReader(attachment);
  if (!reader_ptr) {
    return 0;
  }

  FILE* dst_fp = OpenBinaryFile(dst_utf8_path, "wb");
  if (!dst_fp) {
    EPDFBaidu_AttachmentCloseReader(reader_ptr);
    if (out_status) {
      *out_status = kPathStatusIoFailed;
    }
    return 0;
  }

  const bool want_sha = out_sha256_hex && sha256_cap >= 65;
  AttachmentSha256 sha256;

  DataVector<uint8_t> chunk(kPathExtractChunkBytes);
  uint64_t total = 0;
  int status = kPathStatusSuccess;
  while (true) {
    unsigned long got = 0;
    FPDF_BOOL eof = 0;
    if (!EPDFBaidu_AttachmentReadChunk(reader_ptr, chunk.data(),
                                       static_cast<unsigned long>(chunk.size()),
                                       &got, &eof)) {
      status = kPathStatusCodecFailed;
      break;
    }
    if (got > 0) {
      total += got;
      if (max_decoded_bytes > 0 && total > max_decoded_bytes) {
        status = kPathStatusLimitExceeded;
        break;
      }
      if (fwrite(chunk.data(), 1, got, dst_fp) != got) {
        status = kPathStatusIoFailed;
        break;
      }
      if (want_sha && !sha256.Update(pdfium::span(chunk).first(got))) {
        status = kPathStatusCodecFailed;
        break;
      }
    }
    if (eof || got == 0) {
      break;
    }
  }

  EPDFBaidu_AttachmentCloseReader(reader_ptr);
  if (!CloseOutputStream(dst_fp) && status == kPathStatusSuccess) {
    status = kPathStatusIoFailed;
  }
  std::array<uint8_t, 32> sha256_digest = {};
  if (status == kPathStatusSuccess && want_sha && !sha256.Finish(sha256_digest)) {
    status = kPathStatusCodecFailed;
  }

  if (status != kPathStatusSuccess) {
    UnlinkUtf8File(dst_utf8_path);
    if (out_status) {
      *out_status = status;
    }
    return 0;
  }

  if (want_sha) {
    WriteSha256Hex(sha256_digest, out_sha256_hex, sha256_cap);
  }
  if (out_size) {
    *out_size = total;
  }
  if (out_status) {
    *out_status = kPathStatusSuccess;
  }
  return 1;
}

FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_AttachmentDigestSha256(FPDF_ATTACHMENT attachment,
                                 uint64_t max_decoded_bytes,
                                 char* out_sha256_hex,
                                 unsigned long sha256_cap,
                                 int* out_status) {
  if (out_status) {
    *out_status = kPathStatusNoFileStream;
  }
  if (!out_sha256_hex || sha256_cap < 65) {
    return 0;
  }

  void* reader_ptr = EPDFBaidu_AttachmentOpenReader(attachment);
  if (!reader_ptr) {
    return 0;
  }

  AttachmentSha256 sha256;
  DataVector<uint8_t> chunk(kPathExtractChunkBytes);
  uint64_t total = 0;
  int status = kPathStatusSuccess;

  while (true) {
    unsigned long got = 0;
    FPDF_BOOL eof = 0;
    if (!EPDFBaidu_AttachmentReadChunk(reader_ptr, chunk.data(),
                                       static_cast<unsigned long>(chunk.size()),
                                       &got, &eof)) {
      status = kPathStatusCodecFailed;
      break;
    }
    if (got > 0) {
      total += got;
      if (max_decoded_bytes > 0 && total > max_decoded_bytes) {
        status = kPathStatusLimitExceeded;
        break;
      }
      if (!sha256.Update(pdfium::span(chunk).first(got))) {
        status = kPathStatusCodecFailed;
        break;
      }
    }
    if (eof || got == 0) {
      break;
    }
  }

  EPDFBaidu_AttachmentCloseReader(reader_ptr);
  std::array<uint8_t, 32> sha256_digest = {};
  if (status == kPathStatusSuccess && !sha256.Finish(sha256_digest)) {
    status = kPathStatusCodecFailed;
  }
  if (status != kPathStatusSuccess) {
    if (out_status) {
      *out_status = status;
    }
    return 0;
  }

  WriteSha256Hex(sha256_digest, out_sha256_hex, sha256_cap);
  if (out_status) {
    *out_status = kPathStatusSuccess;
  }
  return 1;
}
