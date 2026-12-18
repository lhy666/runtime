// Copyright 2026 Baidu Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef FPDFSDK_EPDF_BAIDU_FILE_STREAM_H_
#define FPDFSDK_EPDF_BAIDU_FILE_STREAM_H_

#include <stdio.h>

#include <array>
#include <limits>
#include <optional>
#include <utility>

#include "build/build_config.h"
#include "core/fpdfapi/parser/cpdf_number.h"
#include "core/fxcrt/bytestring.h"
#include "core/fxcrt/cfx_fileaccess_stream.h"
#include "core/fxcrt/compiler_specific.h"
#include "core/fxcrt/fx_stream.h"
#include "core/fxcrt/retain_ptr.h"
#include "core/fxcrt/span.h"
#include "core/fxcrt/widestring.h"

#if !BUILDFLAG(IS_WIN)
#include <unistd.h>
#endif

namespace epdf_baidu {

inline constexpr int kPathStatusSuccess = 0;
inline constexpr int kPathStatusNoFileStream = 1;
inline constexpr int kPathStatusCodecFailed = 2;
inline constexpr int kPathStatusLimitExceeded = 3;
inline constexpr int kPathStatusIoFailed = 4;

inline constexpr size_t kPathIngestChunkBytes = 1024 * 1024;
inline constexpr size_t kPathExtractChunkBytes = 256 * 1024;

inline FILE* OpenBinaryFile(const char* utf8_path, const char* mode) {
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

inline void UnlinkUtf8File(const char* utf8_path) {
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

inline bool CloseOutputStream(FILE* fp) {
  if (!fp) {
    return false;
  }
  const bool flush_ok = fflush(fp) == 0 && !ferror(fp);
  const bool close_ok = fclose(fp) == 0;
  return flush_ok && close_ok;
}

inline void WriteSha256Hex(const std::array<uint8_t, 32>& digest,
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

inline RetainPtr<CPDF_Number> MakeSizeNumber(uint64_t value) {
  if (value <= static_cast<uint64_t>(std::numeric_limits<int>::max())) {
    return pdfium::MakeRetain<CPDF_Number>(static_cast<int>(value));
  }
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

  bool TryGetKnownSha256(std::array<uint8_t, 32>* out_sha256) const override {
    if (!known_sha256_.has_value() || !out_sha256) {
      return false;
    }
    *out_sha256 = *known_sha256_;
    return true;
  }

  bool ReadBlockAtOffset(pdfium::span<uint8_t> buffer,
                         FX_FILESIZE offset) override {
    if (buffer.empty()) {
      return offset >= 0 && offset <= GetSize();
    }
    return stream_ && stream_->ReadBlockAtOffset(buffer, offset);
  }

 private:
  SelfDeletingFileStream(
      RetainPtr<CFX_FileAccessStream> stream,
      ByteString temp_path,
      std::optional<std::array<uint8_t, 32>> known_sha256 = std::nullopt)
      : stream_(std::move(stream)),
        temp_path_(std::move(temp_path)),
        known_sha256_(known_sha256) {}

  ~SelfDeletingFileStream() override {
    stream_.Reset();
    UnlinkUtf8File(temp_path_.c_str());
  }

  RetainPtr<CFX_FileAccessStream> stream_;
  ByteString temp_path_;
  std::optional<std::array<uint8_t, 32>> known_sha256_;
};

}  // namespace epdf_baidu

#endif  // FPDFSDK_EPDF_BAIDU_FILE_STREAM_H_
