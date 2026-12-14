// Copyright 2016 The PDFium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Original code copyright 2014 Foxit Software Inc. http://www.foxitsoftware.com

#ifndef CORE_FPDFAPI_PARSER_CPDF_CRYPTO_HANDLER_H_
#define CORE_FPDFAPI_PARSER_CPDF_CRYPTO_HANDLER_H_

#include <stddef.h>
#include <stdint.h>

#include <array>
#include <memory>
#include <optional>

#include "core/fdrm/fx_crypt.h"
#include "core/fxcrt/binary_buffer.h"
#include "core/fxcrt/bytestring.h"
#include "core/fxcrt/data_vector.h"
#include "core/fxcrt/fx_memory_wrappers.h"
#include "core/fxcrt/retain_ptr.h"
#include "core/fxcrt/span.h"

class CPDF_Dictionary;
class CPDF_Object;
// EmbedPDF(baidu-large-attachment-64bit): forward-declare stream/archive for
// streaming encryption helper.
class CPDF_Stream;
class IFX_ArchiveStream;

class CPDF_CryptoHandler {
 public:
  enum class Cipher {
    kNone = 0,
    kRC4 = 1,
    kAES = 2,
    kAES2 = 3,
  };

  static bool IsValidKeyLength(Cipher cipher, size_t key_len);
  static bool RequiresPerObjectKeyDerivation(Cipher cipher, size_t key_len);
  static bool IsSignatureDictionary(const CPDF_Dictionary* dictionary);

  CPDF_CryptoHandler(Cipher cipher, pdfium::span<const uint8_t> key);
  ~CPDF_CryptoHandler();

  bool DecryptObjectTree(RetainPtr<CPDF_Object> object);

  // EmbedPDF(save-security): nullopt when the secure random source can't
  // give an AES IV. The save must fail then.
  std::optional<DataVector<uint8_t>> EncryptContent(
      uint32_t objnum,
      uint32_t gennum,
      pdfium::span<const uint8_t> source) const;
  // EmbedPDF(baidu-large-attachment-64bit): O(1)-memory streaming encryption
  // for large file-backed streams.
  uint64_t EncryptedSize(uint64_t plain_size) const;
  bool EncryptStreamToArchive(uint32_t objnum,
                              uint32_t gennum,
                              const CPDF_Stream* src,
                              IFX_ArchiveStream* archive) const;

  bool IsCipherAES() const;

 private:
  size_t DecryptGetSize(size_t src_size);
  void* DecryptStart(uint32_t objnum, uint32_t gennum);
  ByteString Decrypt(uint32_t objnum, uint32_t gennum, const ByteString& str);
  bool DecryptStream(void* context,
                     pdfium::span<const uint8_t> source,
                     BinaryBuffer& dest_buf);
  bool DecryptFinish(void* context, BinaryBuffer& dest_buf);
  void PopulateKey(uint32_t objnum,
                   uint32_t gennum,
                   pdfium::span<uint8_t> key) const;

  const size_t key_len_;
  const Cipher cipher_;
  std::unique_ptr<CRYPT_aes_context, FxFreeDeleter> aes_context_;
  std::array<uint8_t, 32> encrypt_key_ = {};
};

#endif  // CORE_FPDFAPI_PARSER_CPDF_CRYPTO_HANDLER_H_
