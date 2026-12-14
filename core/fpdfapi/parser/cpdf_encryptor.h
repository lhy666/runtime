// Copyright 2017 The PDFium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Original code copyright 2014 Foxit Software Inc. http://www.foxitsoftware.com

#ifndef CORE_FPDFAPI_PARSER_CPDF_ENCRYPTOR_H_
#define CORE_FPDFAPI_PARSER_CPDF_ENCRYPTOR_H_

#include <stdint.h>

#include <optional>

#include "core/fxcrt/data_vector.h"
#include "core/fxcrt/span.h"
#include "core/fxcrt/unowned_ptr.h"

class CPDF_CryptoHandler;
// EmbedPDF(baidu-large-attachment-64bit): forward-declare stream/archive for
// streaming encryption helper.
class CPDF_Stream;
class IFX_ArchiveStream;

class CPDF_Encryptor {
 public:
  // EmbedPDF(save-generations): the encryptor carries the object's
  // generation.
  CPDF_Encryptor(const CPDF_CryptoHandler* pHandler,
                 int objnum,
                 uint32_t generation = 0);
  ~CPDF_Encryptor();

  // EmbedPDF(save-security): nullopt when the content can't be encrypted.
  std::optional<DataVector<uint8_t>> Encrypt(
      pdfium::span<const uint8_t> src_data) const;
  // EmbedPDF(baidu-large-attachment-64bit): 64-bit encrypted size and O(1)
  // streaming encryption for large file-backed streams.
  uint64_t EncryptedSize(uint64_t plain_size) const;
  bool EncryptStreamToArchive(const CPDF_Stream* src,
                              IFX_ArchiveStream* archive) const;

 private:
  UnownedPtr<const CPDF_CryptoHandler> const handler_;
  const int obj_num_;
  const uint32_t generation_;
};

#endif  // CORE_FPDFAPI_PARSER_CPDF_ENCRYPTOR_H_
