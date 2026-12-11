// Copyright 2018 The PDFium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Original code copyright 2014 Foxit Software Inc. http://www.foxitsoftware.com

#ifndef CORE_FXCRT_FX_NUMBER_H_
#define CORE_FXCRT_FX_NUMBER_H_

#include <stdint.h>

#include <optional>
#include <variant>

#include "core/fxcrt/bytestring.h"

class FX_Number {
 public:
  FX_Number();
  explicit FX_Number(uint32_t value) = delete;  // catch misuse.
  explicit FX_Number(int32_t value);
  explicit FX_Number(float value);
  explicit FX_Number(ByteStringView str);

  // EmbedPDF(baidu-large-file-64bit): construct 64-bit integer numbers for
  // offsets/lengths exceeding 32-bit without changing int32_t/float overloads.
  static FX_Number FromInt64(int64_t value);

  bool IsInteger() const;
  bool IsSigned() const;
  // EmbedPDF(baidu-large-file-64bit): true only when parsed/constructed integer
  // exceeded 32-bit storage and carries an exact int64_t value.
  bool HasWideInt() const { return wide_int_.has_value(); }

  int32_t GetSigned() const;  // Underflow/Overflow possible.
  // EmbedPDF(baidu-large-file-64bit): exact 64-bit integer accessor for byte
  // offsets and stream lengths > 2 GiB / 4 GiB.
  int64_t GetSigned64() const;
  float GetFloat() const;

 private:
  std::variant<uint32_t, int32_t, float> value_ = 0u;
  std::optional<int64_t> wide_int_;
};

#endif  // CORE_FXCRT_FX_NUMBER_H_
