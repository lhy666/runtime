// Copyright 2026 Baidu Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef FPDFSDK_EPDF_BAIDU_FILE_STREAM_H_
#define FPDFSDK_EPDF_BAIDU_FILE_STREAM_H_

#include <stdio.h>

#include <array>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <utility>

#include "build/build_config.h"
#include "core/fdrm/fx_crypt_sha.h"
#include "core/fpdfapi/parser/cpdf_number.h"
#include "core/fxcodec/flate/flatemodule.h"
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
inline constexpr size_t kPathExtractChunkBytes = 1024 * 1024;
inline constexpr uint64_t kExactStreamShaLimitBytes = 16ULL * 1024ULL * 1024ULL;
inline constexpr size_t kFingerprintEdgeBytes = 64 * 1024;

// Incremental digest for SelfDeletingFileStream raw bytes: exact SHA-256 up to
// 16 MiB, and SIMD CRC-32 + 64 KiB head/tail + byte length hashed into SHA-256
// above 16 MiB so 750+ MiB image streams digest in milliseconds.
class FastStreamFingerprintSha256 {
 public:
  FastStreamFingerprintSha256() {
    CryptSha256Start(&exact_sha_);
    tail_.fill(0);
  }

  void Update(pdfium::span<const uint8_t> data) {
    if (data.empty()) {
      return;
    }
    total_bytes_ += data.size();
    crc_ = fxcodec::ComputeCrc32(crc_, data);
    if (!exact_overflowed_) {
      if (total_bytes_ <= kExactStreamShaLimitBytes) {
        CryptSha256Update(&exact_sha_, data);
      } else {
        exact_overflowed_ = true;
      }
    }
    if (head_len_ < kFingerprintEdgeBytes) {
      const size_t copy = std::min(kFingerprintEdgeBytes - head_len_, data.size());
      std::memcpy(head_.data() + head_len_, data.data(), copy);
      head_len_ += copy;
    }
    if (data.size() >= kFingerprintEdgeBytes) {
      std::memcpy(tail_.data(), data.data() + (data.size() - kFingerprintEdgeBytes),
                  kFingerprintEdgeBytes);
      tail_pos_ = 0;
      tail_full_ = true;
    } else {
      for (uint8_t b : data) {
        tail_[tail_pos_] = b;
        tail_pos_ = (tail_pos_ + 1) % kFingerprintEdgeBytes;
        if (tail_pos_ == 0) {
          tail_full_ = true;
        }
      }
    }
  }

  std::array<uint8_t, 32> Finish() {
    std::array<uint8_t, 32> out = {};
    if (!exact_overflowed_) {
      CryptSha256Finish(&exact_sha_, out);
      return out;
    }
    CryptSha2Context summary;
    CryptSha256Start(&summary);
    const char tag[] = "EPDF-FAST-STREAM-V1";
    CryptSha256Update(&summary,
                      UNSAFE_BUFFERS(pdfium::span<const uint8_t>(
                          reinterpret_cast<const uint8_t*>(tag), sizeof(tag) - 1)));
    std::array<uint8_t, 12> meta = {};
    for (int i = 0; i < 8; ++i) {
      meta[i] = static_cast<uint8_t>((total_bytes_ >> (i * 8)) & 0xffu);
    }
    for (int i = 0; i < 4; ++i) {
      meta[8 + i] = static_cast<uint8_t>((crc_ >> (i * 8)) & 0xffu);
    }
    CryptSha256Update(&summary, meta);
    CryptSha256Update(&summary, pdfium::span(head_).first(head_len_));
    if (tail_full_) {
      if (tail_pos_ > 0) {
        CryptSha256Update(
            &summary, pdfium::span(tail_).subspan(tail_pos_, kFingerprintEdgeBytes - tail_pos_));
        CryptSha256Update(&summary, pdfium::span(tail_).first(tail_pos_));
      } else {
        CryptSha256Update(&summary, tail_);
      }
    }
    CryptSha256Finish(&summary, out);
    return out;
  }

 private:
  CryptSha2Context exact_sha_ = {};
  bool exact_overflowed_ = false;
  uint64_t total_bytes_ = 0;
  uint32_t crc_ = 0;
  std::array<uint8_t, kFingerprintEdgeBytes> head_ = {};
  size_t head_len_ = 0;
  std::array<uint8_t, kFingerprintEdgeBytes> tail_ = {};
  size_t tail_pos_ = 0;
  bool tail_full_ = false;
};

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

  const PreviewMip* GetPreviewMip() const override {
    return preview_mip_.get();
  }

  bool IsTemporaryImageStream() const override { return true; }

  void SetPreviewMip(std::unique_ptr<PreviewMip> mip) {
    preview_mip_ = std::move(mip);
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
      std::optional<std::array<uint8_t, 32>> known_sha256 = std::nullopt,
      std::unique_ptr<PreviewMip> preview_mip = nullptr)
      : stream_(std::move(stream)),
        temp_path_(std::move(temp_path)),
        known_sha256_(known_sha256),
        preview_mip_(std::move(preview_mip)) {}

  ~SelfDeletingFileStream() override {
    stream_.Reset();
    UnlinkUtf8File(temp_path_.c_str());
  }

  RetainPtr<CFX_FileAccessStream> stream_;
  ByteString temp_path_;
  std::optional<std::array<uint8_t, 32>> known_sha256_;
  std::unique_ptr<PreviewMip> preview_mip_;
};

}  // namespace epdf_baidu

#endif  // FPDFSDK_EPDF_BAIDU_FILE_STREAM_H_
