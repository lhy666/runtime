// Copyright 2026 Baidu Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "public/epdf_baidu_attachment.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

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
#include "core/fxcrt/cfx_datetime.h"
#include "core/fxcrt/data_vector.h"
#include "core/fxcrt/numerics/safe_conversions.h"
#include "core/fxcrt/unowned_ptr.h"
#include "fpdfsdk/cpdfsdk_helpers.h"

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

RetainPtr<CPDF_Number> MakeSizeNumber(uint64_t value) {
  if (value <= static_cast<uint64_t>(std::numeric_limits<int>::max())) {
    return pdfium::MakeRetain<CPDF_Number>(static_cast<int>(value));
  }
  return pdfium::MakeRetain<CPDF_Number>(static_cast<float>(value));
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
  DataVector<uint8_t> compressed;
  uint64_t total_input = 0;
  bool failed = false;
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
  CPDF_Object* file = CPDFObjectFromFPDFAttachment(attachment);
  if (!doc || !file || !file->IsWritable() || !file->IsDictionary()) {
    return nullptr;
  }

  RetainPtr<CPDF_Dictionary> spec_dict;
  if (file->GetObjNum() != 0) {
    RetainPtr<CPDF_Object> promoted =
        doc->GetMutableIndirectObject(file->GetObjNum());
    spec_dict = ToDictionary(std::move(promoted));
  } else {
    spec_dict.Reset(file->AsMutableDictionary());
  }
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

  const bool ok = writer->deflater->DeflateChunk(
      chunk, [writer](pdfium::span<const uint8_t> compressed_chunk) {
        writer->compressed.insert(writer->compressed.end(),
                                  compressed_chunk.begin(),
                                  compressed_chunk.end());
        return true;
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
        w->compressed.insert(w->compressed.end(), compressed_chunk.begin(),
                             compressed_chunk.end());
        return true;
      });
  if (!finished) {
    return 0;
  }

  std::array<uint8_t, 16> md5_digest = {};
  CryptMd5Finish(&writer->md5, md5_digest);
  std::array<uint8_t, 32> sha256_digest = {};
  CryptSha256Finish(&writer->sha256, sha256_digest);

  ScopedFPDFDocumentView view(FPDFDocumentFromCPDFDocument(writer->doc.get()));
  auto stream_dict = writer->doc->New<CPDF_Dictionary>();
  stream_dict->SetNewFor<CPDF_Name>("Type", "EmbeddedFile");
  stream_dict->SetNewFor<CPDF_Name>("Filter", "FlateDecode");
  stream_dict->SetFor(pdfium::stream::kDL, MakeSizeNumber(writer->total_input));

  auto params = stream_dict->SetNewFor<CPDF_Dictionary>("Params");
  params->SetFor("Size", MakeSizeNumber(writer->total_input));
  CFX_DateTime now = CFX_DateTime::Now();
  params->SetNewFor<CPDF_String>(
      "CreationDate",
      ByteString::Format("D:%d%02d%02d%02d%02d%02d", now.GetYear(),
                         now.GetMonth(), now.GetDay(), now.GetHour(),
                         now.GetMinute(), now.GetSecond()));
  params->SetNewFor<CPDF_String>("CheckSum", md5_digest,
                                 CPDF_String::DataType::kIsHex);

  auto stream = writer->doc->NewIndirect<CPDF_Stream>(
      std::move(writer->compressed), std::move(stream_dict));
  auto ef_dict = writer->file_spec->SetNewFor<CPDF_Dictionary>("EF");
  ef_dict->SetNewFor<CPDF_Reference>("F", writer->doc.get(),
                                     stream->GetObjNum());

  if (out_sha256_hex && sha256_cap >= 65) {
    static constexpr char kHex[] = "0123456789abcdef";
    auto out = UNSAFE_BUFFERS(
        pdfium::span(out_sha256_hex, static_cast<size_t>(sha256_cap)));
    for (size_t i = 0; i < 32; ++i) {
      out[i * 2] = kHex[sha256_digest[i] >> 4];
      out[i * 2 + 1] = kHex[sha256_digest[i] & 0x0f];
    }
    out[64] = '\0';
  }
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
  auto read_size_obj = [](const CPDF_Object* val, uint64_t* out) -> bool {
    if (!val || !val->IsNumber()) {
      return false;
    }
    const CPDF_Number* num_obj = val->AsNumber();
    if (num_obj->IsInteger()) {
      const int iv = num_obj->GetInteger();
      if (iv < 0) {
        return false;
      }
      *out = static_cast<uint64_t>(iv);
      return true;
    }
    const float fv = num_obj->GetNumber();
    if (fv < 0.0f) {
      return false;
    }
    *out = static_cast<uint64_t>(fv);
    return true;
  };
  CPDF_FileSpec spec(pdfium::WrapRetain(file));
  RetainPtr<const CPDF_Dictionary> params = spec.GetParamsDict();
  if (params && read_size_obj(params->GetObjectFor("Size").Get(), out_size)) {
    return 1;
  }
  RetainPtr<const CPDF_Stream> stream = spec.GetFileStream();
  if (stream &&
      read_size_obj(stream->GetDict()->GetObjectFor(pdfium::stream::kDL).Get(),
                    out_size)) {
    return 1;
  }
  return 0;
}
