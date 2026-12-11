// Copyright 2016 The PDFium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Original code copyright 2014 Foxit Software Inc. http://www.foxitsoftware.com

#ifndef CORE_FPDFAPI_PARSER_CPDF_NUMBER_H_
#define CORE_FPDFAPI_PARSER_CPDF_NUMBER_H_

#include "core/fpdfapi/parser/cpdf_object.h"
#include "core/fxcrt/bytestring.h"
#include "core/fxcrt/fx_number.h"
#include "core/fxcrt/retain_ptr.h"

class CPDF_Number final : public CPDF_Object {
 public:
  CONSTRUCT_VIA_MAKE_RETAIN;

  // EmbedPDF(baidu-large-file-64bit): construct wide 64-bit PDF numbers.
  static RetainPtr<CPDF_Number> FromInt64(int64_t value);

  // CPDF_Object:
  Type GetType() const override;
  RetainPtr<CPDF_Object> Clone() const override;
  ByteString GetString() const override;
  float GetNumber() const override;
  int GetInteger() const override;
  // EmbedPDF(baidu-large-file-64bit): exact 64-bit integer accessor.
  int64_t GetInteger64() const override;
  void SetString(const ByteString& str) override;
  CPDF_Number* AsMutableNumber() override;
  // EmbedPDF(save-generations): writers carry the write context.
  using CPDF_Object::WriteTo;
  bool WriteTo(IFX_ArchiveStream* archive,
               const CPDF_Encryptor* encryptor,
               const CPDF_WriteContext* context) const override;

  bool IsInteger() const { return number_.IsInteger(); }

 private:
  CPDF_Number();
  explicit CPDF_Number(int value);
  explicit CPDF_Number(float value);
  explicit CPDF_Number(ByteStringView str);
  explicit CPDF_Number(const FX_Number& number);
  ~CPDF_Number() override;

  FX_Number number_;
};

inline CPDF_Number* ToNumber(CPDF_Object* obj) {
  return obj ? obj->AsMutableNumber() : nullptr;
}

inline const CPDF_Number* ToNumber(const CPDF_Object* obj) {
  return obj ? obj->AsNumber() : nullptr;
}

inline RetainPtr<CPDF_Number> ToNumber(RetainPtr<CPDF_Object> obj) {
  return RetainPtr<CPDF_Number>(ToNumber(obj.Get()));
}

inline RetainPtr<const CPDF_Number> ToNumber(RetainPtr<const CPDF_Object> obj) {
  return RetainPtr<const CPDF_Number>(ToNumber(obj.Get()));
}

#endif  // CORE_FPDFAPI_PARSER_CPDF_NUMBER_H_
