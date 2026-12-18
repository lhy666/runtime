// Copyright 2014 The PDFium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Original code copyright 2014 Foxit Software Inc. http://www.foxitsoftware.com

#include "core/fxcodec/flate/flatemodule.h"

#include <stddef.h>

#include <algorithm>
#include <limits>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "core/fxcodec/data_and_bytes_consumed.h"
#include "core/fxcodec/image_predictors.h"
#include "core/fxcodec/scanlinedecoder.h"
#include "core/fxcrt/check.h"
#include "core/fxcrt/data_vector.h"
#include "core/fxcrt/fixed_size_data_vector.h"
#include "core/fxcrt/fx_ceil_div.h"
#include "core/fxcrt/fx_extension.h"
#include "core/fxcrt/fx_safe_types.h"
#include "core/fxcrt/notreached.h"
#include "core/fxcrt/numerics/safe_conversions.h"
#include "core/fxcrt/raw_span.h"
#include "core/fxcrt/span.h"
#include "core/fxcrt/span_util.h"
#include "core/fxcrt/stl_util.h"
#include "core/fxge/calculate_pitch.h"

#if defined(USE_SYSTEM_ZLIB)
#include <zlib.h>
#else
#include "third_party/zlib/zlib.h"
#endif

extern "C" {

static void* my_alloc_func(void* opaque,
                           unsigned int items,
                           unsigned int size) {
  return FX_Alloc2D(uint8_t, items, size);
}

static void my_free_func(void* opaque, void* address) {
  FX_Free(address);
}

}  // extern "C"

namespace fxcodec {

namespace {

// EmbedPDF(baidu-flate-64bit): remove 1 GiB FlateGetPossiblyTruncatedTotalOut cap.
uint32_t FlateGetPossiblyTruncatedTotalIn(z_stream* context) {
  return pdfium::saturated_cast<uint32_t>(context->total_in);
}

// EmbedPDF(redaction): at a zlib level, for the images a redaction rewrites.
size_t FlateCompress(pdfium::span<const uint8_t> src_span,
                     pdfium::span<uint8_t> dest_span,
                     int level) {
  const auto src_size = pdfium::checked_cast<unsigned long>(src_span.size());
  auto dest_size = pdfium::checked_cast<unsigned long>(dest_span.size());
  if (compress2(dest_span.data(), &dest_size, src_span.data(), src_size,
                level) != Z_OK) {
    return 0;
  }
  return pdfium::checked_cast<size_t>(dest_size);
}

z_stream* FlateInit() {
  z_stream* p = FX_Alloc(z_stream, 1);
  p->zalloc = my_alloc_func;
  p->zfree = my_free_func;
  inflateInit(p);
  return p;
}

void FlateInput(z_stream* context, pdfium::span<const uint8_t> src_buf) {
  context->next_in = const_cast<unsigned char*>(src_buf.data());
  context->avail_in = static_cast<uint32_t>(src_buf.size());
}

bool FlateOutput(z_stream* context, pdfium::span<uint8_t> dest_span) {
  // EmbedPDF(baidu-flate-64bit): compute produced bytes directly from
  // avail_out so streams >= 1 GiB do not clamp to zero and zero-fill chunks.
  context->next_out = dest_span.data();
  const uint32_t want = pdfium::checked_cast<uint32_t>(dest_span.size());
  context->avail_out = want;
  bool ret = inflate(static_cast<z_stream*>(context), Z_SYNC_FLUSH) == Z_OK;

  const size_t produced = static_cast<size_t>(want - context->avail_out);
  std::ranges::fill(dest_span.subspan(produced), 0);

  return ret;
}

// EmbedPDF(baidu-streaming-image-undo): inflate into `dest_span` while pulling
// compressed chunks on demand from a seekable file reader.
void FlateOutputFromReader(z_stream* context,
                           const FlateModule::RawBlockReadFn& reader,
                           FX_FILESIZE src_size,
                           FX_FILESIZE* src_offset,
                           pdfium::span<uint8_t> in_buf,
                           pdfium::span<uint8_t> dest_span) {
  context->next_out = dest_span.data();
  const uint32_t want = pdfium::checked_cast<uint32_t>(dest_span.size());
  context->avail_out = want;
  while (context->avail_out > 0) {
    if (context->avail_in == 0 && *src_offset < src_size) {
      const size_t step = static_cast<size_t>(std::min<FX_FILESIZE>(
          src_size - *src_offset, static_cast<FX_FILESIZE>(in_buf.size())));
      auto slice = in_buf.first(step);
      if (!reader || !reader(*src_offset, slice)) {
        break;
      }
      *src_offset += static_cast<FX_FILESIZE>(step);
      context->next_in = slice.data();
      context->avail_in = static_cast<uint32_t>(step);
    }
    const int rc = inflate(context, Z_SYNC_FLUSH);
    if (rc == Z_STREAM_END || (rc != Z_OK && rc != Z_BUF_ERROR)) {
      break;
    }
    if (rc == Z_BUF_ERROR && context->avail_in == 0 && *src_offset >= src_size) {
      break;
    }
  }
  const size_t produced = static_cast<size_t>(want - context->avail_out);
  std::ranges::fill(dest_span.subspan(produced), 0);
}

uint32_t FlateGetAvailOut(z_stream* context) {
  return context->avail_out;
}

void FlateEnd(z_stream* context) {
  inflateEnd(context);
  FX_Free(context);
}

// For use with std::unique_ptr<z_stream>.
struct FlateDeleter {
  inline void operator()(z_stream* context) { FlateEnd(context); }
};

class CLZWDecoder {
 public:
  CLZWDecoder(pdfium::span<const uint8_t> src_span, bool early_change);

  bool Decode();
  uint32_t GetSrcSize() const { return fxcrt::CeilDiv(src_bit_pos_, 8); }
  DataVector<uint8_t> TakeDestBuf() {
    dest_buf_.resize(dest_byte_pos_);
    return std::move(dest_buf_);
  }

 private:
  void AddCode(uint32_t prefix_code, uint8_t append_char);
  void DecodeString(uint32_t code);
  bool ExpandDestBuf(size_t additional_size);

  pdfium::raw_span<const uint8_t> const src_span_;
  DataVector<uint8_t> dest_buf_;
  uint32_t src_bit_pos_ = 0;
  uint32_t dest_byte_pos_ = 0;  // Size used.
  uint32_t stack_len_ = 0;
  FixedSizeDataVector<uint8_t> decode_stack_;
  const uint8_t early_change_;
  uint8_t code_len_ = 9;
  uint32_t current_code_ = 0;
  FixedSizeDataVector<uint32_t> codes_;
};

CLZWDecoder::CLZWDecoder(pdfium::span<const uint8_t> src_span,
                         bool early_change)
    : src_span_(src_span),
      decode_stack_(FixedSizeDataVector<uint8_t>::Zeroed(4000)),
      early_change_(early_change ? 1 : 0),
      codes_(FixedSizeDataVector<uint32_t>::Zeroed(5021)) {}

void CLZWDecoder::AddCode(uint32_t prefix_code, uint8_t append_char) {
  if (current_code_ + early_change_ == 4094) {
    return;
  }

  pdfium::span<uint32_t> codes_span = codes_.span();
  codes_span[current_code_++] = (prefix_code << 16) | append_char;
  if (current_code_ + early_change_ == 512 - 258) {
    code_len_ = 10;
  } else if (current_code_ + early_change_ == 1024 - 258) {
    code_len_ = 11;
  } else if (current_code_ + early_change_ == 2048 - 258) {
    code_len_ = 12;
  }
}

void CLZWDecoder::DecodeString(uint32_t code) {
  pdfium::span<uint8_t> decode_span = decode_stack_.span();
  pdfium::span<const uint32_t> codes_span = codes_.span();
  while (true) {
    int index = code - 258;
    if (index < 0 || static_cast<uint32_t>(index) >= current_code_) {
      break;
    }

    uint32_t data = codes_span[index];
    if (stack_len_ >= decode_span.size()) {
      return;
    }

    decode_span[stack_len_++] = static_cast<uint8_t>(data);
    code = data >> 16;
  }
  if (stack_len_ >= decode_span.size()) {
    return;
  }

  decode_span[stack_len_++] = static_cast<uint8_t>(code);
}

bool CLZWDecoder::ExpandDestBuf(size_t additional_size) {
  FX_SAFE_SIZE_T new_size = std::max(dest_buf_.size() / 2, additional_size);
  new_size += dest_buf_.size();
  if (!new_size.IsValid()) {
    dest_buf_.clear();
    return false;
  }

  dest_buf_.resize(new_size.ValueOrDie());
  return true;
}

bool CLZWDecoder::Decode() {
  pdfium::span<uint8_t> decode_span = decode_stack_.span();
  uint32_t old_code = 0xFFFFFFFF;
  uint8_t last_char = 0;

  // In one PDF test set, 40% of Decode() calls did not need to realloc with
  // this size.
  dest_buf_.resize(512);
  while (true) {
    if (src_bit_pos_ + code_len_ > src_span_.size() * 8) {
      break;
    }

    int byte_pos = src_bit_pos_ / 8;
    int bit_pos = src_bit_pos_ % 8;
    uint8_t bit_left = code_len_;
    uint32_t code = 0;
    if (bit_pos) {
      bit_left -= 8 - bit_pos;
      code = (src_span_[byte_pos++] & ((1 << (8 - bit_pos)) - 1)) << bit_left;
    }
    if (bit_left < 8) {
      code |= src_span_[byte_pos] >> (8 - bit_left);
    } else {
      bit_left -= 8;
      code |= src_span_[byte_pos++] << bit_left;
      if (bit_left) {
        code |= src_span_[byte_pos] >> (8 - bit_left);
      }
    }
    src_bit_pos_ += code_len_;

    if (code < 256) {
      if (dest_byte_pos_ >= dest_buf_.size()) {
        if (!ExpandDestBuf(dest_byte_pos_ - dest_buf_.size() + 1)) {
          return false;
        }
      }

      dest_buf_[dest_byte_pos_] = static_cast<uint8_t>(code);
      dest_byte_pos_++;
      last_char = (uint8_t)code;
      if (old_code != 0xFFFFFFFF) {
        AddCode(old_code, last_char);
      }
      old_code = code;
      continue;
    }
    if (code == 256) {
      code_len_ = 9;
      current_code_ = 0;
      old_code = 0xFFFFFFFF;
      continue;
    }
    if (code == 257) {
      break;
    }

    // Case where |code| is 258 or greater.
    if (old_code == 0xFFFFFFFF) {
      return false;
    }

    DCHECK(old_code < 256 || old_code >= 258);
    stack_len_ = 0;
    if (code - 258 >= current_code_) {
      if (stack_len_ < decode_stack_.size()) {
        decode_span[stack_len_++] = last_char;
      }
      DecodeString(old_code);
    } else {
      DecodeString(code);
    }

    FX_SAFE_UINT32 safe_required_size = dest_byte_pos_;
    safe_required_size += stack_len_;
    if (!safe_required_size.IsValid()) {
      return false;
    }

    uint32_t required_size = safe_required_size.ValueOrDie();
    if (required_size > dest_buf_.size()) {
      if (!ExpandDestBuf(required_size - dest_buf_.size())) {
        return false;
      }
    }

    for (uint32_t i = 0; i < stack_len_; i++) {
      dest_buf_[dest_byte_pos_ + i] = decode_span[stack_len_ - i - 1];
    }
    dest_byte_pos_ += stack_len_;
    last_char = decode_span[stack_len_ - 1];
    if (old_code >= 258 && old_code - 258 >= current_code_) {
      break;
    }

    AddCode(old_code, last_char);
    old_code = code;
  }
  return dest_byte_pos_ != 0;
}

uint32_t EstimateFlateUncompressBufferSize(uint32_t orig_size,
                                           size_t src_size) {
  static constexpr uint32_t kMaxInitialAllocSize = 10000000;
  uint32_t guess_size =
      orig_size ? orig_size : pdfium::checked_cast<uint32_t>(src_size * 2);
  return std::min(guess_size, kMaxInitialAllocSize);
}

DataAndBytesConsumed FlateUncompress(pdfium::span<const uint8_t> src_buf,
                                     uint32_t orig_size) {
  // EmbedPDF(sliced-load): the loop moved into FlateUncompressor, which a
  // caller can pause; here it runs whole buffers at a time, as this always
  // has.
  FlateUncompressor uncompressor(src_buf, orig_size);
  while (uncompressor.Continue(std::numeric_limits<size_t>::max())) {
  }
  return uncompressor.TakeResult();
}

class FlateScanlineDecoder : public ScanlineDecoder {
 public:
  FlateScanlineDecoder(pdfium::span<const uint8_t> src_span,
                       int width,
                       int height,
                       int nComps,
                       int bpc);
  ~FlateScanlineDecoder() override;

  // ScanlineDecoder:
  [[nodiscard]] bool Rewind() override;
  pdfium::span<uint8_t> GetNextLine() override;
  uint32_t GetSrcOffset() override;

 protected:
  std::unique_ptr<z_stream, FlateDeleter> flate_;
  const pdfium::raw_span<const uint8_t> src_buf_;
  FixedSizeDataVector<uint8_t> scanline_;
};

FlateScanlineDecoder::FlateScanlineDecoder(pdfium::span<const uint8_t> src_span,
                                           int width,
                                           int height,
                                           int nComps,
                                           int bpc)
    : ScanlineDecoder(width,
                      height,
                      width,
                      height,
                      nComps,
                      bpc,
                      fxge::CalculatePitch8OrDie(bpc, nComps, width)),
      src_buf_(src_span),
      scanline_(FixedSizeDataVector<uint8_t>::Zeroed(pitch_)) {}

FlateScanlineDecoder::~FlateScanlineDecoder() {
  // Span in superclass can't outlive our buffer.
  last_scanline_ = pdfium::span<uint8_t>();
}

bool FlateScanlineDecoder::Rewind() {
  flate_.reset(FlateInit());
  if (!flate_) {
    return false;
  }

  FlateInput(flate_.get(), src_buf_);
  return true;
}

pdfium::span<uint8_t> FlateScanlineDecoder::GetNextLine() {
  FlateOutput(flate_.get(), scanline_);
  return scanline_;
}

uint32_t FlateScanlineDecoder::GetSrcOffset() {
  return FlateGetPossiblyTruncatedTotalIn(flate_.get());
}

class FlatePredictorScanlineDecoder final : public FlateScanlineDecoder {
 public:
  FlatePredictorScanlineDecoder(pdfium::span<const uint8_t> src_span,
                                int width,
                                int height,
                                int comps,
                                int bpc,
                                PredictorType predictor,
                                int Colors,
                                int BitsPerComponent,
                                int Columns);
  ~FlatePredictorScanlineDecoder() override;

  // ScanlineDecoder:
  bool Rewind() override;
  pdfium::span<uint8_t> GetNextLine() override;

 private:
  void GetNextLineWithPredictedPitch();
  void GetNextLineWithoutPredictedPitch();
  size_t CopyAndAdvanceLine(size_t bytes_to_go);

  const PredictorType predictor_;
  int colors_ = 0;
  int bits_per_component_ = 0;
  int columns_ = 0;
  uint32_t predict_pitch_ = 0;
  size_t left_over_ = 0;
  FixedSizeDataVector<uint8_t> last_line_;
  FixedSizeDataVector<uint8_t> predict_buffer_;
  FixedSizeDataVector<uint8_t> predict_raw_;
};

FlatePredictorScanlineDecoder::FlatePredictorScanlineDecoder(
    pdfium::span<const uint8_t> src_span,
    int width,
    int height,
    int comps,
    int bpc,
    PredictorType predictor,
    int Colors,
    int BitsPerComponent,
    int Columns)
    : FlateScanlineDecoder(src_span, width, height, comps, bpc),
      predictor_(predictor) {
  DCHECK(predictor_ != PredictorType::kNone);
  if (BitsPerComponent * Colors * Columns == 0) {
    BitsPerComponent = bpc_;
    Colors = comps_;
    Columns = orig_width_;
  }
  colors_ = Colors;
  bits_per_component_ = BitsPerComponent;
  columns_ = Columns;
  predict_pitch_ =
      fxge::CalculatePitch8OrDie(bits_per_component_, colors_, columns_);
  last_line_ = FixedSizeDataVector<uint8_t>::Zeroed(predict_pitch_);
  predict_buffer_ = FixedSizeDataVector<uint8_t>::Zeroed(predict_pitch_);
  predict_raw_ = FixedSizeDataVector<uint8_t>::Zeroed(predict_pitch_ + 1);
}

FlatePredictorScanlineDecoder::~FlatePredictorScanlineDecoder() {
  // Span in superclass can't outlive our buffer.
  last_scanline_ = pdfium::span<uint8_t>();
}

bool FlatePredictorScanlineDecoder::Rewind() {
  if (!FlateScanlineDecoder::Rewind()) {
    return false;
  }

  left_over_ = 0;
  std::ranges::fill(last_line_.span(), 0);
  return true;
}

pdfium::span<uint8_t> FlatePredictorScanlineDecoder::GetNextLine() {
  if (pitch_ == predict_pitch_) {
    GetNextLineWithPredictedPitch();
  } else {
    GetNextLineWithoutPredictedPitch();
  }
  return scanline_;
}

void FlatePredictorScanlineDecoder::GetNextLineWithPredictedPitch() {
  switch (predictor_) {
    case PredictorType::kPng: {
      const uint32_t row_size =
          fxge::CalculatePitch8OrDie(bits_per_component_, colors_, columns_);
      const uint32_t bytes_per_pixel =
          fxcrt::CeilDiv(bits_per_component_ * colors_, 8);
      FlateOutput(flate_.get(), predict_raw_);
      PngPredictLine(scanline_, predict_raw_, last_line_, row_size,
                     bytes_per_pixel);
      fxcrt::Copy(scanline_.first(predict_pitch_), last_line_.span());
      break;
    }
    case PredictorType::kTiff: {
      FlateOutput(flate_.get(), scanline_);
      TiffPredictLine(scanline_.first(predict_pitch_), bpc_, comps_,
                      output_width_);
      break;
    }
    case PredictorType::kNone: {
      NOTREACHED();
    }
  }
}

void FlatePredictorScanlineDecoder::GetNextLineWithoutPredictedPitch() {
  size_t bytes_to_go = pitch_;
  size_t read_leftover = left_over_ > bytes_to_go ? bytes_to_go : left_over_;
  if (read_leftover) {
    fxcrt::Copy(
        predict_buffer_.subspan(predict_pitch_ - left_over_, read_leftover),
        scanline_.span());
    left_over_ -= read_leftover;
    bytes_to_go -= read_leftover;
  }
  const uint32_t row_size =
      fxge::CalculatePitch8OrDie(bits_per_component_, colors_, columns_);
  const uint32_t bytes_per_pixel =
      fxcrt::CeilDiv(bits_per_component_ * colors_, 8);
  switch (predictor_) {
    case PredictorType::kPng: {
      while (bytes_to_go) {
        FlateOutput(flate_.get(), predict_raw_);
        PngPredictLine(predict_buffer_, predict_raw_, last_line_, row_size,
                       bytes_per_pixel);
        fxcrt::Copy(predict_buffer_.span(), last_line_.span());
        bytes_to_go = CopyAndAdvanceLine(bytes_to_go);
      }
      break;
    }
    case PredictorType::kTiff: {
      while (bytes_to_go) {
        FlateOutput(flate_.get(), predict_buffer_);
        TiffPredictLine(predict_buffer_, bits_per_component_, colors_,
                        columns_);
        bytes_to_go = CopyAndAdvanceLine(bytes_to_go);
      }
      break;
    }
    case PredictorType::kNone: {
      NOTREACHED();
    }
  }
}

size_t FlatePredictorScanlineDecoder::CopyAndAdvanceLine(size_t bytes_to_go) {
  size_t read_bytes = std::min<size_t>(predict_pitch_, bytes_to_go);
  fxcrt::Copy(predict_buffer_.first(read_bytes),
              scanline_.subspan(pitch_ - bytes_to_go));
  left_over_ += predict_pitch_ - read_bytes;
  return bytes_to_go - read_bytes;
}

// EmbedPDF(baidu-streaming-image-undo): file-backed streaming Flate scanline
// decoders avoiding contiguous multi-hundred-MB compressed stream allocation.
class FlateFileScanlineDecoder : public ScanlineDecoder {
 public:
  FlateFileScanlineDecoder(FlateModule::RawBlockReadFn block_reader,
                           FX_FILESIZE src_size,
                           int width,
                           int height,
                           int nComps,
                           int bpc)
      : ScanlineDecoder(width,
                        height,
                        width,
                        height,
                        nComps,
                        bpc,
                        fxge::CalculatePitch8OrDie(bpc, nComps, width)),
        block_reader_(std::move(block_reader)),
        src_size_(src_size),
        in_buf_(256 * 1024),
        scanline_(FixedSizeDataVector<uint8_t>::Zeroed(pitch_)) {}

  ~FlateFileScanlineDecoder() override {
    last_scanline_ = pdfium::span<uint8_t>();
  }

  [[nodiscard]] bool Rewind() override {
    flate_.reset(FlateInit());
    if (!flate_) {
      return false;
    }
    src_offset_ = 0;
    flate_->next_in = nullptr;
    flate_->avail_in = 0;
    return true;
  }

  pdfium::span<uint8_t> GetNextLine() override {
    FlateOutputFromReader(flate_.get(), block_reader_, src_size_, &src_offset_,
                          in_buf_, scanline_);
    return scanline_;
  }

  uint32_t GetSrcOffset() override {
    return pdfium::saturated_cast<uint32_t>(
        src_offset_ - (flate_ ? static_cast<FX_FILESIZE>(flate_->avail_in) : 0));
  }

 protected:
  void ReadPredictedRaw(pdfium::span<uint8_t> dst) {
    FlateOutputFromReader(flate_.get(), block_reader_, src_size_, &src_offset_,
                          in_buf_, dst);
  }

  std::unique_ptr<z_stream, FlateDeleter> flate_;
  FlateModule::RawBlockReadFn block_reader_;
  FX_FILESIZE src_size_ = 0;
  FX_FILESIZE src_offset_ = 0;
  DataVector<uint8_t> in_buf_;
  FixedSizeDataVector<uint8_t> scanline_;
};

class FlateFilePredictorScanlineDecoder final : public FlateFileScanlineDecoder {
 public:
  FlateFilePredictorScanlineDecoder(FlateModule::RawBlockReadFn block_reader,
                                    FX_FILESIZE src_size,
                                    int width,
                                    int height,
                                    int comps,
                                    int bpc,
                                    PredictorType predictor,
                                    int Colors,
                                    int BitsPerComponent,
                                    int Columns)
      : FlateFileScanlineDecoder(std::move(block_reader),
                                 src_size,
                                 width,
                                 height,
                                 comps,
                                 bpc),
        predictor_(predictor) {
    DCHECK(predictor_ != PredictorType::kNone);
    if (BitsPerComponent * Colors * Columns == 0) {
      BitsPerComponent = bpc_;
      Colors = comps_;
      Columns = orig_width_;
    }
    colors_ = Colors;
    bits_per_component_ = BitsPerComponent;
    columns_ = Columns;
    predict_pitch_ =
        fxge::CalculatePitch8OrDie(bits_per_component_, colors_, columns_);
    last_line_ = FixedSizeDataVector<uint8_t>::Zeroed(predict_pitch_);
    predict_buffer_ = FixedSizeDataVector<uint8_t>::Zeroed(predict_pitch_);
    predict_raw_ = FixedSizeDataVector<uint8_t>::Zeroed(predict_pitch_ + 1);
  }

  ~FlateFilePredictorScanlineDecoder() override {
    last_scanline_ = pdfium::span<uint8_t>();
  }

  bool Rewind() override {
    if (!FlateFileScanlineDecoder::Rewind()) {
      return false;
    }
    left_over_ = 0;
    std::ranges::fill(last_line_.span(), 0);
    return true;
  }

  pdfium::span<uint8_t> GetNextLine() override {
    if (pitch_ == predict_pitch_) {
      const uint32_t row_size =
          fxge::CalculatePitch8OrDie(bits_per_component_, colors_, columns_);
      const uint32_t bytes_per_pixel =
          fxcrt::CeilDiv(bits_per_component_ * colors_, 8);
      if (predictor_ == PredictorType::kPng) {
        ReadPredictedRaw(predict_raw_);
        PngPredictLine(scanline_, predict_raw_, last_line_, row_size,
                       bytes_per_pixel);
        fxcrt::Copy(scanline_.first(predict_pitch_), last_line_.span());
      } else {
        ReadPredictedRaw(scanline_);
        TiffPredictLine(scanline_.first(predict_pitch_), bpc_, comps_,
                        output_width_);
      }
      return scanline_;
    }
    size_t bytes_to_go = pitch_;
    size_t read_leftover = left_over_ > bytes_to_go ? bytes_to_go : left_over_;
    if (read_leftover) {
      fxcrt::Copy(
          predict_buffer_.subspan(predict_pitch_ - left_over_, read_leftover),
          scanline_.span());
      left_over_ -= read_leftover;
      bytes_to_go -= read_leftover;
    }
    const uint32_t row_size =
        fxge::CalculatePitch8OrDie(bits_per_component_, colors_, columns_);
    const uint32_t bytes_per_pixel =
        fxcrt::CeilDiv(bits_per_component_ * colors_, 8);
    auto advance = [&]() {
      size_t read_bytes = std::min<size_t>(predict_pitch_, bytes_to_go);
      fxcrt::Copy(predict_buffer_.first(read_bytes),
                  scanline_.subspan(pitch_ - bytes_to_go));
      left_over_ += predict_pitch_ - read_bytes;
      bytes_to_go -= read_bytes;
    };
    while (bytes_to_go) {
      if (predictor_ == PredictorType::kPng) {
        ReadPredictedRaw(predict_raw_);
        PngPredictLine(predict_buffer_, predict_raw_, last_line_, row_size,
                       bytes_per_pixel);
        fxcrt::Copy(predict_buffer_.span(), last_line_.span());
      } else {
        ReadPredictedRaw(predict_buffer_);
        TiffPredictLine(predict_buffer_, bits_per_component_, colors_,
                        columns_);
      }
      advance();
    }
    return scanline_;
  }

 private:
  const PredictorType predictor_;
  int colors_ = 0;
  int bits_per_component_ = 0;
  int columns_ = 0;
  uint32_t predict_pitch_ = 0;
  size_t left_over_ = 0;
  FixedSizeDataVector<uint8_t> last_line_;
  FixedSizeDataVector<uint8_t> predict_buffer_;
  FixedSizeDataVector<uint8_t> predict_raw_;
};

}  // namespace

// EmbedPDF(sliced-load): FlateUncompressor is upstream's FlateUncompress() loop
// split into pieces a caller can pause between.
void FlateUncompressor::ContextDeleter::operator()(z_stream_s* context) const {
  FlateEnd(context);
}

FlateUncompressor::FlateUncompressor(pdfium::span<const uint8_t> src_buf,
                                     uint32_t orig_size)
    : context_(FlateInit()),
      buf_size_(EstimateFlateUncompressBufferSize(orig_size, src_buf.size())),
      last_buf_size_(buf_size_) {
  if (context_) {
    FlateInput(context_.get(), src_buf);
    cur_buf_ = DataVector<uint8_t>(buf_size_);
  }
}

FlateUncompressor::~FlateUncompressor() = default;

bool FlateUncompressor::Continue(size_t max_bytes) {
  if (done_) {
    return false;
  }
  if (!context_) {
    done_ = true;
    return false;
  }
  max_bytes = std::max<size_t>(max_bytes, 1);
  if (!inflated_) {
    Inflate(max_bytes);
    return true;
  }
  Join(max_bytes);
  return !done_;
}

// Inflating a buffer in pieces gives the bytes inflating it at once does.
void FlateUncompressor::Inflate(size_t max_bytes) {
  const size_t piece = std::min(max_bytes, cur_buf_.size() - cur_filled_);
  const bool ret = FlateOutput(
      context_.get(), pdfium::span(cur_buf_).subspan(cur_filled_, piece));
  const uint32_t avail_buf_size = FlateGetAvailOut(context_.get());
  const size_t step_produced = piece - avail_buf_size;
  cur_filled_ += step_produced;
  // EmbedPDF(baidu-flate-64bit): accumulate exact size_t total without 1 GiB clamp.
  FX_SAFE_SIZE_T safe_total = total_out_;
  safe_total += step_produced;
  total_out_ = safe_total.ValueOrDie();
  if (!ret || avail_buf_size != 0) {
    last_buf_size_ = pdfium::checked_cast<uint32_t>(cur_filled_);
    result_tmp_bufs_.push_back(std::move(cur_buf_));
    inflated_ = true;
    dest_size_ = total_out_;
    if (result_tmp_bufs_.size() == 1) {
      CHECK_LE(dest_size_, buf_size_);
      result_ = std::move(result_tmp_bufs_.front());
      result_.resize(dest_size_);
      result_tmp_bufs_.clear();
      done_ = true;
    } else {
      result_.reserve(dest_size_);
    }
    return;
  }
  if (cur_filled_ == cur_buf_.size()) {
    result_tmp_bufs_.push_back(std::move(cur_buf_));
    cur_buf_ = DataVector<uint8_t>(buf_size_);
    cur_filled_ = 0;
  }
}

// Joins the buffers into one, up to `max_bytes` at a time, freeing each once
// it is copied.
void FlateUncompressor::Join(size_t max_bytes) {
  size_t budget = max_bytes;
  while (next_buf_ < result_tmp_bufs_.size() && result_.size() < dest_size_) {
    DataVector<uint8_t>& tmp_buf = result_tmp_bufs_[next_buf_];
    const size_t tmp_buf_size =
        next_buf_ + 1 < result_tmp_bufs_.size() ? buf_size_ : last_buf_size_;
    const size_t copied = result_.size() - joined_before_next_;
    const size_t left_in_buf =
        std::min(tmp_buf_size, dest_size_ - joined_before_next_) - copied;
    const size_t piece = std::min(left_in_buf, budget);
    result_.insert(result_.end(), tmp_buf.begin() + copied,
                   tmp_buf.begin() + copied + piece);
    budget -= piece;
    if (piece == left_in_buf) {
      DataVector<uint8_t>().swap(tmp_buf);
      ++next_buf_;
      joined_before_next_ = result_.size();
    }
    if (budget == 0) {
      break;
    }
  }
  if (next_buf_ >= result_tmp_bufs_.size() || result_.size() >= dest_size_) {
    result_tmp_bufs_.clear();
    done_ = true;
  }
}

DataAndBytesConsumed FlateUncompressor::TakeResult() {
  CHECK(done_);
  if (!context_) {
    return {DataVector<uint8_t>(), 0u};
  }
  return {std::move(result_), FlateGetPossiblyTruncatedTotalIn(context_.get())};
}

// static
std::unique_ptr<ScanlineDecoder> FlateModule::CreateDecoder(
    pdfium::span<const uint8_t> src_span,
    int width,
    int height,
    int nComps,
    int bpc,
    int predictor,
    int Colors,
    int BitsPerComponent,
    int Columns) {
  PredictorType predictor_type = GetPredictor(predictor);
  if (predictor_type == PredictorType::kNone) {
    return std::make_unique<FlateScanlineDecoder>(src_span, width, height,
                                                  nComps, bpc);
  }
  return std::make_unique<FlatePredictorScanlineDecoder>(
      src_span, width, height, nComps, bpc, predictor_type, Colors,
      BitsPerComponent, Columns);
}

// EmbedPDF(baidu-streaming-image-undo): file-backed streaming Flate decoder.
// static
std::unique_ptr<ScanlineDecoder> FlateModule::CreateFileDecoder(
    RawBlockReadFn block_reader,
    FX_FILESIZE src_size,
    int width,
    int height,
    int nComps,
    int bpc,
    int predictor,
    int Colors,
    int BitsPerComponent,
    int Columns) {
  PredictorType predictor_type = GetPredictor(predictor);
  if (predictor_type == PredictorType::kNone) {
    return std::make_unique<FlateFileScanlineDecoder>(
        std::move(block_reader), src_size, width, height, nComps, bpc);
  }
  return std::make_unique<FlateFilePredictorScanlineDecoder>(
      std::move(block_reader), src_size, width, height, nComps, bpc,
      predictor_type, Colors, BitsPerComponent, Columns);
}

// static
DataAndBytesConsumed FlateModule::FlateOrLZWDecode(
    bool bLZW,
    pdfium::span<const uint8_t> src_span,
    bool bEarlyChange,
    int predictor,
    int Colors,
    int BitsPerComponent,
    int Columns,
    uint32_t estimated_size) {
  DataVector<uint8_t> dest_buf;
  uint32_t bytes_consumed = FX_INVALID_OFFSET;

  if (bLZW) {
    auto decoder = std::make_unique<CLZWDecoder>(src_span, bEarlyChange);
    if (!decoder->Decode()) {
      return {std::move(dest_buf), bytes_consumed};
    }

    dest_buf = decoder->TakeDestBuf();
    bytes_consumed = decoder->GetSrcSize();
  } else {
    DataAndBytesConsumed result = FlateUncompress(src_span, estimated_size);
    dest_buf = std::move(result.data);
    bytes_consumed = result.bytes_consumed;
  }

  return ApplyPredictor(std::move(dest_buf), predictor, Colors,
                        BitsPerComponent, Columns, bytes_consumed);
}

// EmbedPDF(attachments): streams a large attachment out in bounded chunks.
// static
FlateModule::SinkDecodeStatus FlateModule::FlateDecodeToSink(
    pdfium::span<const uint8_t> src_span,
    uint64_t max_decoded_bytes,
    const std::function<bool(pdfium::span<const uint8_t>)>& sink,
    uint64_t* total_out) {
  *total_out = 0;
  std::unique_ptr<z_stream, FlateDeleter> context(FlateInit());
  if (!context) {
    return SinkDecodeStatus::kSinkError;
  }

  FlateInput(context.get(), src_span);

  // One reusable chunk keeps peak memory bounded no matter how large the
  // decoded output is.
  static constexpr uint32_t kChunkSize = 1 << 20;  // 1 MiB
  DataVector<uint8_t> chunk(kChunkSize);
  uint64_t total = 0;
  while (true) {
    const bool ret = FlateOutput(context.get(), chunk);
    const uint32_t avail_buf_size = FlateGetAvailOut(context.get());
    const uint32_t produced = kChunkSize - avail_buf_size;
    if (produced > 0) {
      total += produced;
      if (max_decoded_bytes && total > max_decoded_bytes) {
        *total_out = total - produced;
        return SinkDecodeStatus::kLimitExceeded;
      }
      if (!sink(pdfium::span(chunk).first(produced))) {
        *total_out = total - produced;
        return SinkDecodeStatus::kSinkError;
      }
    }
    if (!ret || avail_buf_size != 0) {
      break;
    }
  }
  *total_out = total;
  return SinkDecodeStatus::kSuccess;
}

// static
DataVector<uint8_t> FlateModule::Encode(pdfium::span<const uint8_t> src_span) {
  // EmbedPDF(redaction): the default level; a redaction asks for its own.
  return Encode(src_span, Z_DEFAULT_COMPRESSION);
}

// static
DataVector<uint8_t> FlateModule::Encode(pdfium::span<const uint8_t> src_span,
                                        int level) {
  FX_SAFE_SIZE_T safe_dest_size = src_span.size();
  safe_dest_size += src_span.size() / 1000;
  safe_dest_size += 12;
  DataVector<uint8_t> dest_buf(safe_dest_size.ValueOrDie());
  size_t compressed_size = FlateCompress(src_span, dest_buf, level);
  dest_buf.resize(compressed_size);
  return dest_buf;
}

// EmbedPDF(baidu-flate-64bit): O(1)-memory incremental deflater and inflater.
void StreamingFlateDeflater::DeflateDeleter::operator()(
    z_stream_s* context) const {
  if (context) {
    deflateEnd(context);
    FX_Free(context);
  }
}

StreamingFlateDeflater::StreamingFlateDeflater(int level) {
  z_stream* p = FX_Alloc(z_stream, 1);
  p->zalloc = my_alloc_func;
  p->zfree = my_free_func;
  if (deflateInit(p, level) != Z_OK) {
    FX_Free(p);
    return;
  }
  context_.reset(p);
  valid_ = true;
}

StreamingFlateDeflater::~StreamingFlateDeflater() = default;

bool StreamingFlateDeflater::DeflateChunk(
    pdfium::span<const uint8_t> input,
    const std::function<bool(pdfium::span<const uint8_t>)>& sink) {
  if (!valid_ || finished_ || !sink) {
    return false;
  }
  if (input.empty()) {
    return true;
  }
  DataVector<uint8_t> out_buf(65536);
  context_->next_in = const_cast<uint8_t*>(input.data());
  context_->avail_in = pdfium::checked_cast<uint32_t>(input.size());
  while (context_->avail_in > 0) {
    context_->next_out = out_buf.data();
    context_->avail_out = pdfium::checked_cast<uint32_t>(out_buf.size());
    const int rc = deflate(context_.get(), Z_NO_FLUSH);
    if (rc == Z_STREAM_ERROR) {
      return false;
    }
    const size_t produced = out_buf.size() - context_->avail_out;
    if (produced > 0 && !sink(pdfium::span(out_buf).first(produced))) {
      return false;
    }
  }
  return true;
}

bool StreamingFlateDeflater::Finish(
    const std::function<bool(pdfium::span<const uint8_t>)>& sink) {
  if (!valid_ || finished_ || !sink) {
    return false;
  }
  DataVector<uint8_t> out_buf(65536);
  context_->next_in = nullptr;
  context_->avail_in = 0;
  while (true) {
    context_->next_out = out_buf.data();
    context_->avail_out = pdfium::checked_cast<uint32_t>(out_buf.size());
    const int rc = deflate(context_.get(), Z_FINISH);
    if (rc != Z_OK && rc != Z_STREAM_END) {
      return false;
    }
    const size_t produced = out_buf.size() - context_->avail_out;
    if (produced > 0 && !sink(pdfium::span(out_buf).first(produced))) {
      return false;
    }
    if (rc == Z_STREAM_END) {
      finished_ = true;
      return true;
    }
  }
}

void StreamingFlateInflater::InflateDeleter::operator()(
    z_stream_s* context) const {
  if (context) {
    FlateEnd(context);
  }
}

StreamingFlateInflater::StreamingFlateInflater(RawReadFn raw_reader)
    : raw_reader_(std::move(raw_reader)), in_buf_(65536) {
  z_stream* p = FlateInit();
  if (!p) {
    return;
  }
  p->next_in = nullptr;
  p->avail_in = 0;
  context_.reset(p);
  valid_ = true;
}

StreamingFlateInflater::~StreamingFlateInflater() = default;

bool StreamingFlateInflater::ReadChunk(pdfium::span<uint8_t> out_buf,
                                       size_t* out_read,
                                       bool* out_eof) {
  if (out_read) {
    *out_read = 0;
  }
  if (out_eof) {
    *out_eof = stream_ended_;
  }
  if (!valid_ || !out_read || !out_eof) {
    return false;
  }
  if (stream_ended_) {
    *out_eof = true;
    return true;
  }
  if (out_buf.empty()) {
    *out_read = 0;
    *out_eof = false;
    return true;
  }

  context_->next_out = out_buf.data();
  context_->avail_out = pdfium::checked_cast<uint32_t>(out_buf.size());

  while (context_->avail_out > 0 && !stream_ended_) {
    if (context_->avail_in == 0 && !input_eof_) {
      const size_t got = raw_reader_ ? raw_reader_(in_buf_) : 0;
      if (got == 0) {
        input_eof_ = true;
      } else {
        context_->next_in = in_buf_.data();
        context_->avail_in = pdfium::checked_cast<uint32_t>(got);
      }
    }
    if (context_->avail_in == 0 && input_eof_) {
      stream_ended_ = true;
      break;
    }
    const int rc = inflate(context_.get(), Z_SYNC_FLUSH);
    if (rc == Z_STREAM_END) {
      stream_ended_ = true;
      break;
    }
    if (rc != Z_OK && rc != Z_BUF_ERROR) {
      // Match FlateDecodeToSink: stop gracefully on trailing garbage.
      stream_ended_ = true;
      break;
    }
    if (rc == Z_BUF_ERROR && context_->avail_in == 0 && input_eof_) {
      stream_ended_ = true;
      break;
    }
  }

  *out_read = out_buf.size() - context_->avail_out;
  *out_eof = stream_ended_ && context_->avail_out > 0;
  if (stream_ended_ && *out_read == 0) {
    *out_eof = true;
  }
  return true;
}

// EmbedPDF(baidu-streaming-image-undo): incremental CRC-32 and strict zlib
// validator for streaming PNG IDAT verification.
uint32_t ComputeCrc32(uint32_t initial_crc, pdfium::span<const uint8_t> data) {
  if (data.empty()) {
    return initial_crc;
  }
  return static_cast<uint32_t>(
      crc32(static_cast<uLong>(initial_crc), data.data(),
            pdfium::checked_cast<uInt>(data.size())));
}

void StreamingZlibValidator::InflateDeleter::operator()(
    z_stream_s* context) const {
  if (context) {
    FlateEnd(context);
  }
}

StreamingZlibValidator::StreamingZlibValidator() {
  z_stream* p = FlateInit();
  if (!p) {
    return;
  }
  p->next_in = nullptr;
  p->avail_in = 0;
  context_.reset(p);
  valid_ = true;
}

StreamingZlibValidator::~StreamingZlibValidator() = default;

bool StreamingZlibValidator::FeedChunk(
    pdfium::span<const uint8_t> input,
    const std::function<bool(pdfium::span<const uint8_t>)>& visitor) {
  if (!valid_) {
    return false;
  }
  if (input.empty()) {
    return true;
  }
  if (stream_ended_) {
    return false;
  }
  DataVector<uint8_t> out_buf(65536);
  context_->next_in = const_cast<uint8_t*>(input.data());
  context_->avail_in = pdfium::checked_cast<uint32_t>(input.size());
  while (context_->avail_in > 0 && !stream_ended_) {
    context_->next_out = out_buf.data();
    context_->avail_out = pdfium::checked_cast<uint32_t>(out_buf.size());
    const int rc = inflate(context_.get(), Z_NO_FLUSH);
    const size_t produced = out_buf.size() - context_->avail_out;
    if (produced > 0 && visitor &&
        !visitor(pdfium::span(out_buf).first(produced))) {
      valid_ = false;
      return false;
    }
    if (rc == Z_STREAM_END) {
      stream_ended_ = true;
      if (context_->avail_in > 0) {
        valid_ = false;
        return false;
      }
      break;
    }
    if (rc != Z_OK && rc != Z_BUF_ERROR) {
      valid_ = false;
      return false;
    }
    if (rc == Z_BUF_ERROR && context_->avail_out > 0 &&
        context_->avail_in > 0) {
      valid_ = false;
      return false;
    }
  }
  return true;
}

}  // namespace fxcodec
