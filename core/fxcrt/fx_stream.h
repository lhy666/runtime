// Copyright 2014 The PDFium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Original code copyright 2014 Foxit Software Inc. http://www.foxitsoftware.com

#ifndef CORE_FXCRT_FX_STREAM_H_
#define CORE_FXCRT_FX_STREAM_H_

#include <stddef.h>
#include <stdint.h>

#include <array>
#include <vector>

#include "core/fxcrt/bytestring.h"
#include "core/fxcrt/fx_types.h"
#include "core/fxcrt/retain_ptr.h"
#include "core/fxcrt/span.h"

class IFX_WriteStream {
 public:
  // When `size` is 0, treat it as a no-op and return true.
  virtual bool WriteBlock(pdfium::span<const uint8_t> data) = 0;

  bool WriteString(ByteStringView str);
  bool WriteByte(uint8_t byte);
  bool WriteDWord(uint32_t i);
  bool WriteFilesize(FX_FILESIZE size);

 protected:
  virtual ~IFX_WriteStream() = default;
};

class IFX_ArchiveStream : public IFX_WriteStream {
 public:
  virtual FX_FILESIZE CurrentOffset() const = 0;
};

class IFX_StreamWithSize {
 public:
  virtual FX_FILESIZE GetSize() = 0;
};

class IFX_RetainableWriteStream : virtual public Retainable,
                                  public IFX_WriteStream {};

class IFX_SeekableWriteStream : virtual public IFX_StreamWithSize,
                                public IFX_RetainableWriteStream {
 public:
  virtual bool Flush() = 0;
};

class IFX_SeekableReadStream : virtual public Retainable,
                               virtual public IFX_StreamWithSize {
 public:
  virtual bool IsEOF();
  virtual FX_FILESIZE GetPosition();
  [[nodiscard]] virtual bool ReadBlockAtOffset(pdfium::span<uint8_t> buffer,
                                               FX_FILESIZE offset) = 0;

  // EmbedPDF(signatures, layer-door): the stream whose bytes this one
  // presents, for identity comparisons. A view that narrows another stream
  // without changing any byte at any offset (a length clamp) returns the
  // stream it wraps; every other stream, composites included, returns itself.
  // Two streams with the same underlying stream hold the same immutable bytes
  // at the same offsets over their common length.
  virtual IFX_SeekableReadStream* GetUnderlyingStream() { return this; }
  // EmbedPDF(layer-door): whether this stream's bytes stay readable for as
  // long as the stream object itself is retained - it owns them (a container,
  // a memory stream, a file it opened itself), or every stream it wraps does.
  // A stream over a caller's callbacks or memory is not: its bytes are only
  // promised while the caller keeps them. A CPDF_Stream shares a
  // self-contained view between clones instead of copying the bytes.
  virtual bool IsSelfContained() const { return false; }

  // EmbedPDF(baidu-streaming-image-undo): optional cached SHA-256 digest of
  // this immutable self-contained stream's raw bytes, avoiding re-hashing
  // large image streams on canonical page/object digest checks.
  virtual bool TryGetKnownSha256(std::array<uint8_t, 32>* out_sha256) const {
    return false;
  }

  // EmbedPDF(baidu-streaming-image-undo): optional pre-downsampled raw image
  // scanlines (natural RGB/Gray byte order, 8 bpc) cached on the stream for
  // instant thumbnail / viewport rendering without re-inflating huge streams.
  struct PreviewMip {
    uint32_t width = 0;
    uint32_t height = 0;
    uint8_t skip_levels = 0;
    uint8_t channels = 0;
    std::vector<uint8_t> pixels;
  };
  virtual const PreviewMip* GetPreviewMip() const { return nullptr; }
  // EmbedPDF(baidu-streaming-image-undo): true only for SelfDeletingFileStream.
  virtual bool IsTemporaryImageStream() const { return false; }
};

class IFX_SeekableStream : public IFX_SeekableReadStream,
                           public IFX_SeekableWriteStream {};

#endif  // CORE_FXCRT_FX_STREAM_H_
