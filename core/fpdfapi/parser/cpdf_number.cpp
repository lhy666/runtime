// Copyright 2016 The PDFium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Original code copyright 2014 Foxit Software Inc. http://www.foxitsoftware.com

#include "core/fpdfapi/parser/cpdf_number.h"

#include <limits>
#include <sstream>

#include "core/fpdfapi/parser/cpdf_write_generation.h"
#include "core/fxcrt/check.h"
#include "core/fxcrt/fx_stream.h"
#include "core/fxcrt/fx_string_wrappers.h"
#include "core/fxcrt/stream_write_utils.h"

namespace {

ByteString FloatToString(float value) {
  fxcrt::ostringstream sstream;
  WriteFloat(sstream, value);
  return ByteString(sstream);
}

}  // namespace

CPDF_Number::CPDF_Number() = default;

CPDF_Number::CPDF_Number(int value) : number_(value) {}

CPDF_Number::CPDF_Number(float value) : number_(value) {}

CPDF_Number::CPDF_Number(ByteStringView str) : number_(str) {}

// EmbedPDF(baidu-large-file-64bit): construct wide 64-bit PDF numbers.
CPDF_Number::CPDF_Number(const FX_Number& number) : number_(number) {}

CPDF_Number::~CPDF_Number() = default;

// static
RetainPtr<CPDF_Number> CPDF_Number::FromInt64(int64_t value) {
  return pdfium::MakeRetain<CPDF_Number>(FX_Number::FromInt64(value));
}

CPDF_Object::Type CPDF_Number::GetType() const {
  return kNumber;
}

RetainPtr<CPDF_Object> CPDF_Number::Clone() const {
  // EmbedPDF(baidu-large-file-64bit): copy FX_Number verbatim so both
  // wide_int_ (> 4 GiB) and unsigned uint32_t (2..4 GiB) survive Clone().
  return pdfium::MakeRetain<CPDF_Number>(number_);
}

float CPDF_Number::GetNumber() const {
  return number_.GetFloat();
}

int CPDF_Number::GetInteger() const {
  return number_.GetSigned();
}

int64_t CPDF_Number::GetInteger64() const {
  // EmbedPDF(baidu-large-file-64bit): exact 64-bit integer accessor.
  return number_.GetSigned64();
}

CPDF_Number* CPDF_Number::AsMutableNumber() {
  return this;
}

void CPDF_Number::SetString(const ByteString& str) {
  // EmbedPDF(write-generation): a write past the layer's door is a bug.
  DCHECK_PDF_WRITABLE(this);
  number_ = FX_Number(str.AsStringView());
}

ByteString CPDF_Number::GetString() const {
  // EmbedPDF(baidu-large-file-64bit): preserve exact 64-bit and unsigned
  // 32-bit (> INT32_MAX) decimal text instead of wrapping to negative int32.
  if (number_.HasWideInt() ||
      (number_.IsInteger() && !number_.IsSigned() &&
       number_.GetSigned64() > std::numeric_limits<int>::max())) {
    fxcrt::ostringstream sstream;
    sstream << number_.GetSigned64();
    return ByteString(sstream);
  }
  return number_.IsInteger() ? ByteString::FormatInteger(number_.GetSigned())
                             : FloatToString(GetNumber());
}

// EmbedPDF(save-generations): writers carry the write context.
bool CPDF_Number::WriteTo(IFX_ArchiveStream* archive,
                          const CPDF_Encryptor* encryptor,
                          const CPDF_WriteContext* context) const {
  return archive->WriteString(" ") &&
         archive->WriteString(GetString().AsStringView());
}
