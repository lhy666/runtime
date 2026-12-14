// Copyright 2014 The PDFium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Original code copyright 2014 Foxit Software Inc. http://www.foxitsoftware.com

#include "core/fpdfapi/parser/cpdf_crypto_handler.h"

#include <time.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <optional>
#include <stack>
#include <utility>

#include "constants/form_fields.h"
#include "core/fdrm/fx_crypt.h"
#include "core/fpdfapi/parser/cpdf_dictionary.h"
#include "core/fpdfapi/parser/cpdf_number.h"
#include "core/fpdfapi/parser/cpdf_object_walker.h"
#include "core/fpdfapi/parser/cpdf_parser.h"
#include "core/fpdfapi/parser/cpdf_security_handler.h"
#include "core/fpdfapi/parser/cpdf_simple_parser.h"
#include "core/fpdfapi/parser/cpdf_stream.h"
#include "core/fpdfapi/parser/cpdf_stream_acc.h"
#include "core/fpdfapi/parser/cpdf_string.h"
#include "core/fxcrt/check.h"
#include "core/fxcrt/check_op.h"
#include "core/fxcrt/epdf_secure_random.h"
#include "core/fxcrt/fx_stream.h"
#include "core/fxcrt/notreached.h"
#include "core/fxcrt/span_util.h"
#include "core/fxcrt/stl_util.h"

namespace {

constexpr char kContentsKey[] = "Contents";
constexpr char kTypeKey[] = "Type";

struct AESCryptContext {
  bool iv_;
  uint32_t block_offset_;
  CRYPT_aes_context context_;
  std::array<uint8_t, 16> block_;
};

// EmbedPDF(baidu-large-attachment-64bit): seekable O(1)-memory AES-CBC stream
// wrapper over an encrypted file-backed stream.
class AesCbcDecryptedSubStream final : public IFX_SeekableReadStream {
 public:
  CONSTRUCT_VIA_MAKE_RETAIN;

  FX_FILESIZE GetSize() override {
    return static_cast<FX_FILESIZE>(plaintext_size_);
  }

  IFX_SeekableReadStream* GetUnderlyingStream() override {
    return backing_->GetUnderlyingStream();
  }

  bool IsSelfContained() const override { return backing_->IsSelfContained(); }

  bool ReadBlockAtOffset(pdfium::span<uint8_t> buffer,
                         FX_FILESIZE offset) override {
    if (offset < 0) {
      return false;
    }
    const uint64_t start = static_cast<uint64_t>(offset);
    if (start > plaintext_size_ || buffer.size() > plaintext_size_ - start) {
      return false;
    }
    if (buffer.empty()) {
      return true;
    }

    static constexpr uint64_t kMaxBlocksPerChunk = 16384;  // 256 KiB plaintext
    const uint64_t end = start + buffer.size();
    const uint64_t first_block = start / 16;
    const uint64_t last_block = (end - 1) / 16;

    DataVector<uint8_t> cipher_buf;
    DataVector<uint8_t> plain_buf;
    CRYPT_aes_context aes_ctx = {};
    CRYPT_AESSetKey(&aes_ctx, pdfium::span(key_).first(key_len_));

    uint64_t blk = first_block;
    while (blk <= last_block) {
      const uint64_t count =
          std::min<uint64_t>(kMaxBlocksPerChunk, last_block - blk + 1);
      const size_t cipher_bytes = static_cast<size_t>((count + 1) * 16);
      const size_t plain_bytes = static_cast<size_t>(count * 16);
      cipher_buf.resize(cipher_bytes);
      plain_buf.resize(plain_bytes);
      if (!backing_->ReadBlockAtOffset(cipher_buf,
                                       static_cast<FX_FILESIZE>(blk * 16))) {
        return false;
      }
      auto cipher_span = pdfium::span(cipher_buf);
      CRYPT_AESSetIV(&aes_ctx, cipher_span.first<16>());
      CRYPT_AESDecrypt(&aes_ctx, plain_buf, cipher_span.subspan<16>());

      const uint64_t win_start = blk * 16;
      const uint64_t win_end = win_start + plain_bytes;
      const uint64_t copy_start = std::max(start, win_start);
      const uint64_t copy_end = std::min(end, win_end);
      const size_t copy_len = static_cast<size_t>(copy_end - copy_start);
      const size_t src_off = static_cast<size_t>(copy_start - win_start);
      const size_t dst_off = static_cast<size_t>(copy_start - start);
      fxcrt::Copy(pdfium::span(plain_buf).subspan(src_off, copy_len),
                  buffer.subspan(dst_off, copy_len));
      blk += count;
    }
    return true;
  }

 private:
  AesCbcDecryptedSubStream(RetainPtr<IFX_SeekableReadStream> backing,
                           const std::array<uint8_t, 32>& key,
                           size_t key_len,
                           uint64_t plaintext_size)
      : backing_(std::move(backing)),
        key_(key),
        key_len_(key_len),
        plaintext_size_(plaintext_size) {}
  ~AesCbcDecryptedSubStream() override = default;

  RetainPtr<IFX_SeekableReadStream> backing_;
  std::array<uint8_t, 32> key_;
  size_t key_len_;
  uint64_t plaintext_size_;
};

// EmbedPDF(baidu-large-attachment-64bit): O(1)-memory RC4 stream wrapper with
// rolling sequential cursor and reset fallback on backward seeks.
class Rc4DecryptedSubStream final : public IFX_SeekableReadStream {
 public:
  CONSTRUCT_VIA_MAKE_RETAIN;

  FX_FILESIZE GetSize() override { return size_; }

  IFX_SeekableReadStream* GetUnderlyingStream() override {
    return backing_->GetUnderlyingStream();
  }

  bool IsSelfContained() const override { return backing_->IsSelfContained(); }

  bool ReadBlockAtOffset(pdfium::span<uint8_t> buffer,
                         FX_FILESIZE offset) override {
    if (offset < 0 || offset > size_ ||
        static_cast<FX_FILESIZE>(buffer.size()) > size_ - offset) {
      return false;
    }
    if (buffer.empty()) {
      return true;
    }
    if (offset < cursor_) {
      CryptArcFourSetup(&ctx_, pdfium::span(key_).first(key_len_));
      cursor_ = 0;
    }
    if (offset > cursor_) {
      static constexpr size_t kSkipChunk = 64 * 1024;
      DataVector<uint8_t> scratch(
          static_cast<size_t>(std::min<FX_FILESIZE>(kSkipChunk, offset - cursor_)));
      while (cursor_ < offset) {
        const size_t step = static_cast<size_t>(
            std::min<FX_FILESIZE>(scratch.size(), offset - cursor_));
        auto slice = pdfium::span(scratch).first(step);
        if (!backing_->ReadBlockAtOffset(slice, cursor_)) {
          return false;
        }
        CryptArcFourCrypt(&ctx_, slice);
        cursor_ += static_cast<FX_FILESIZE>(step);
      }
    }
    if (!backing_->ReadBlockAtOffset(buffer, offset)) {
      return false;
    }
    CryptArcFourCrypt(&ctx_, buffer);
    cursor_ += static_cast<FX_FILESIZE>(buffer.size());
    return true;
  }

 private:
  Rc4DecryptedSubStream(RetainPtr<IFX_SeekableReadStream> backing,
                        const std::array<uint8_t, 16>& key,
                        size_t key_len,
                        FX_FILESIZE size)
      : backing_(std::move(backing)),
        key_(key),
        key_len_(key_len),
        size_(size) {
    CryptArcFourSetup(&ctx_, pdfium::span(key_).first(key_len_));
  }
  ~Rc4DecryptedSubStream() override = default;

  RetainPtr<IFX_SeekableReadStream> backing_;
  std::array<uint8_t, 16> key_;
  size_t key_len_;
  FX_FILESIZE size_;
  FX_FILESIZE cursor_ = 0;
  CryptRc4Context ctx_ = {};
};

}  // namespace

// static
bool CPDF_CryptoHandler::IsValidKeyLength(Cipher cipher, size_t key_len) {
  switch (cipher) {
    case Cipher::kAES:
      return key_len == 16 || key_len == 32;
    case Cipher::kAES2:
      return key_len == 32;
    case Cipher::kRC4:
      return key_len >= 5 && key_len <= 16;
    case Cipher::kNone:
      return true;
  }
  NOTREACHED();
}

// static
bool CPDF_CryptoHandler::RequiresPerObjectKeyDerivation(Cipher cipher,
                                                        size_t key_len) {
  switch (cipher) {
    case Cipher::kNone:
    case Cipher::kAES2:
      return false;
    case Cipher::kRC4:
      return true;
    case Cipher::kAES:
      return key_len == 16;
  }
  NOTREACHED();
}

// static
bool CPDF_CryptoHandler::IsSignatureDictionary(
    const CPDF_Dictionary* dictionary) {
  if (!dictionary) {
    return false;
  }
  RetainPtr<const CPDF_Object> type_obj =
      dictionary->GetDirectObjectFor(kTypeKey);
  if (!type_obj) {
    type_obj = dictionary->GetDirectObjectFor(pdfium::form_fields::kFT);
  }
  if (!type_obj) {
    return false;
  }
  // EmbedPDF(signatures): a document timestamp's /Contents is a signature
  // too.
  const ByteString type = type_obj->GetString();
  return type == pdfium::form_fields::kSig || type == "DocTimeStamp";
}

// EmbedPDF(save-security): nullopt when no AES IV can be drawn.
std::optional<DataVector<uint8_t>> CPDF_CryptoHandler::EncryptContent(
    uint32_t objnum,
    uint32_t gennum,
    pdfium::span<const uint8_t> source) const {
  if (cipher_ == Cipher::kNone) {
    return ToDataVector(source);
  }
  std::array<uint8_t, 16> realkey;
  size_t realkeylen = realkey.size();
  const bool requires_derivation =
      RequiresPerObjectKeyDerivation(cipher_, key_len_);
  if (requires_derivation) {
    std::array<uint8_t, 32> key1;
    PopulateKey(objnum, gennum, key1);
    if (cipher_ == Cipher::kAES) {
      fxcrt::Copy(ByteStringView("sAlT").unsigned_span(),
                  pdfium::span(key1).subspan(key_len_ + 5));
    }
    size_t len = cipher_ == Cipher::kAES ? key_len_ + 9 : key_len_ + 5;
    CryptMd5Generate(pdfium::span(key1).first(len), realkey);
    realkeylen = std::min(key_len_ + 5, realkeylen);
  }
  if (cipher_ == Cipher::kAES) {
    if (requires_derivation) {
      CRYPT_AESSetKey(aes_context_.get(),
                      pdfium::span(realkey).first(key_len_));
    } else {
      CRYPT_AESSetKey(aes_context_.get(), encrypt_key_);
    }

    static constexpr size_t kIVSize = 16;
    static constexpr size_t kPaddingSize = 16;
    const size_t source_padding_size = source.size() % kPaddingSize;
    const size_t source_data_size = source.size() - source_padding_size;

    DataVector<uint8_t> dest(kIVSize + source_data_size + kPaddingSize);
    auto dest_span = pdfium::span(dest);
    auto dest_iv_span = dest_span.first<kIVSize>();
    auto dest_data_span = dest_span.subspan(kIVSize, source_data_size);
    auto dest_padding_span = dest_span.subspan(kIVSize + source_data_size);

    // EmbedPDF(save-security): the IV comes from the operating system's secure
    // random source, not rand(). Without one, nothing is encrypted.
    if (!EPDF_FillSecureRandom(dest_iv_span)) {
      return std::nullopt;
    }
    CRYPT_AESSetIV(aes_context_.get(), dest_iv_span);
    CRYPT_AESEncrypt(aes_context_.get(), dest_data_span,
                     source.first(source_data_size));

    std::array<uint8_t, kPaddingSize> padding;
    fxcrt::Copy(source.subspan(source_data_size, source_padding_size), padding);
    std::ranges::fill(pdfium::span(padding).subspan(source_padding_size),
                      16 - source_padding_size);
    CRYPT_AESEncrypt(aes_context_.get(), dest_padding_span, padding);
    return dest;
  }
  DataVector<uint8_t> dest(source.begin(), source.end());
  CryptArcFourCryptBlock(dest, pdfium::span(realkey).first(realkeylen));
  return dest;
}

// EmbedPDF(baidu-large-attachment-64bit): exact encrypted stream length for
// streaming save (preserving 0-byte empty stream behavior).
uint64_t CPDF_CryptoHandler::EncryptedSize(uint64_t plain_size) const {
  if (plain_size == 0 || cipher_ == Cipher::kNone || cipher_ == Cipher::kRC4) {
    return plain_size;
  }
  if (cipher_ == Cipher::kAES || cipher_ == Cipher::kAES2) {
    return 16 + ((plain_size / 16) + 1) * 16;
  }
  return plain_size;
}

// EmbedPDF(baidu-large-attachment-64bit): stream-encrypt a file-backed stream
// directly to |archive| in fixed 256 KiB chunks.
bool CPDF_CryptoHandler::EncryptStreamToArchive(
    uint32_t objnum,
    uint32_t gennum,
    const CPDF_Stream* src,
    IFX_ArchiveStream* archive) const {
  if (!src || !archive) {
    return false;
  }
  const uint64_t raw_size = static_cast<uint64_t>(src->GetRawSize());
  if (raw_size == 0) {
    return true;
  }

  static constexpr size_t kChunkBytes = 256 * 1024;  // multiple of 16 bytes
  DataVector<uint8_t> plain_buf(
      static_cast<size_t>(std::min<uint64_t>(kChunkBytes, raw_size)));

  if (cipher_ == Cipher::kNone) {
    uint64_t offset = 0;
    while (offset < raw_size) {
      const size_t step = static_cast<size_t>(
          std::min<uint64_t>(plain_buf.size(), raw_size - offset));
      auto slice = pdfium::span(plain_buf).first(step);
      if (!src->ReadRawBlock(slice, static_cast<FX_FILESIZE>(offset)) ||
          !archive->WriteBlock(slice)) {
        return false;
      }
      offset += step;
    }
    return true;
  }

  std::array<uint8_t, 16> realkey = {};
  size_t realkeylen = realkey.size();
  const bool requires_derivation =
      RequiresPerObjectKeyDerivation(cipher_, key_len_);
  if (requires_derivation) {
    std::array<uint8_t, 32> key1 = {};
    PopulateKey(objnum, gennum, key1);
    if (cipher_ == Cipher::kAES) {
      fxcrt::Copy(ByteStringView("sAlT").unsigned_span(),
                  pdfium::span(key1).subspan(key_len_ + 5));
    }
    const size_t len = cipher_ == Cipher::kAES ? key_len_ + 9 : key_len_ + 5;
    CryptMd5Generate(pdfium::span(key1).first(len), realkey);
    realkeylen = std::min(key_len_ + 5, realkeylen);
  }

  if (cipher_ == Cipher::kAES || cipher_ == Cipher::kAES2) {
    CRYPT_aes_context aes_ctx = {};
    if (requires_derivation) {
      CRYPT_AESSetKey(&aes_ctx, pdfium::span(realkey).first(key_len_));
    } else {
      CRYPT_AESSetKey(&aes_ctx, pdfium::span(encrypt_key_).first(key_len_));
    }

    std::array<uint8_t, 16> iv = {};
    if (!EPDF_FillSecureRandom(iv) || !archive->WriteBlock(iv)) {
      return false;
    }
    CRYPT_AESSetIV(&aes_ctx, iv);

    const size_t tail_bytes = static_cast<size_t>(raw_size % 16);
    const uint64_t aligned_bytes = raw_size - tail_bytes;
    DataVector<uint8_t> cipher_buf(plain_buf.size());

    uint64_t offset = 0;
    while (offset < aligned_bytes) {
      const size_t step = static_cast<size_t>(
          std::min<uint64_t>(plain_buf.size(), aligned_bytes - offset));
      auto in_slice = pdfium::span(plain_buf).first(step);
      auto out_slice = pdfium::span(cipher_buf).first(step);
      if (!src->ReadRawBlock(in_slice, static_cast<FX_FILESIZE>(offset))) {
        return false;
      }
      CRYPT_AESEncrypt(&aes_ctx, out_slice, in_slice);
      if (!archive->WriteBlock(out_slice)) {
        return false;
      }
      offset += step;
    }

    std::array<uint8_t, 16> pad_in = {};
    if (tail_bytes > 0) {
      if (!src->ReadRawBlock(pdfium::span(pad_in).first(tail_bytes),
                             static_cast<FX_FILESIZE>(aligned_bytes))) {
        return false;
      }
    }
    std::ranges::fill(pdfium::span(pad_in).subspan(tail_bytes),
                      static_cast<uint8_t>(16 - tail_bytes));
    std::array<uint8_t, 16> pad_out = {};
    CRYPT_AESEncrypt(&aes_ctx, pad_out, pad_in);
    return archive->WriteBlock(pad_out);
  }

  CryptRc4Context rc4_ctx = {};
  CryptArcFourSetup(&rc4_ctx, pdfium::span(realkey).first(realkeylen));
  uint64_t offset = 0;
  while (offset < raw_size) {
    const size_t step = static_cast<size_t>(
        std::min<uint64_t>(plain_buf.size(), raw_size - offset));
    auto slice = pdfium::span(plain_buf).first(step);
    if (!src->ReadRawBlock(slice, static_cast<FX_FILESIZE>(offset))) {
      return false;
    }
    CryptArcFourCrypt(&rc4_ctx, slice);
    if (!archive->WriteBlock(slice)) {
      return false;
    }
    offset += step;
  }
  return true;
}

void* CPDF_CryptoHandler::DecryptStart(uint32_t objnum, uint32_t gennum) {
  if (cipher_ == Cipher::kNone) {
    return this;
  }

  if (cipher_ == Cipher::kAES) {
    AESCryptContext* context = FX_Alloc(AESCryptContext, 1);
    context->iv_ = true;
    context->block_offset_ = 0;
    if (!RequiresPerObjectKeyDerivation(cipher_, key_len_)) {
      CRYPT_AESSetKey(&context->context_, encrypt_key_);
      return context;
    }
    std::array<uint8_t, 48> key1;
    PopulateKey(objnum, gennum, key1);
    fxcrt::Copy(ByteStringView("sAlT").unsigned_span(),
                pdfium::span(key1).subspan(key_len_ + 5));

    std::array<uint8_t, 16> realkey;
    CryptMd5Generate(pdfium::span(key1).first(key_len_ + 9), realkey);
    CRYPT_AESSetKey(&context->context_, realkey);
    return context;
  }

  std::array<uint8_t, 48> key1;
  PopulateKey(objnum, gennum, key1);

  std::array<uint8_t, 16> realkey;
  CryptMd5Generate(pdfium::span(key1).first(key_len_ + 5), realkey);
  size_t realkeylen = std::min(key_len_ + 5, realkey.size());

  CryptRc4Context* context = FX_Alloc(CryptRc4Context, 1);
  CryptArcFourSetup(context, pdfium::span(realkey).first(realkeylen));
  return context;
}

bool CPDF_CryptoHandler::DecryptStream(void* context,
                                       pdfium::span<const uint8_t> source,
                                       BinaryBuffer& dest_buf) {
  if (!context) {
    return false;
  }

  if (cipher_ == Cipher::kNone) {
    dest_buf.AppendSpan(source);
    return true;
  }
  if (cipher_ == Cipher::kRC4) {
    size_t old_size = dest_buf.GetSize();
    dest_buf.AppendSpan(source);
    CryptArcFourCrypt(
        static_cast<CryptRc4Context*>(context),
        dest_buf.GetMutableSpan().subspan(old_size, source.size()));
    return true;
  }
  AESCryptContext* ctx = static_cast<AESCryptContext*>(context);
  uint32_t src_off = 0;
  uint32_t src_left = source.size();
  while (true) {
    uint32_t copy_size = 16 - ctx->block_offset_;
    if (copy_size > src_left) {
      copy_size = src_left;
    }
    fxcrt::Copy(source.subspan(src_off, copy_size),
                pdfium::span(ctx->block_).subspan(ctx->block_offset_));

    src_off += copy_size;
    src_left -= copy_size;
    ctx->block_offset_ += copy_size;
    if (ctx->block_offset_ == 16) {
      if (ctx->iv_) {
        CRYPT_AESSetIV(&ctx->context_, ctx->block_);
        ctx->iv_ = false;
        ctx->block_offset_ = 0;
      } else if (src_off < source.size()) {
        std::array<uint8_t, 16> block_buf;
        CRYPT_AESDecrypt(&ctx->context_, block_buf, ctx->block_);
        dest_buf.AppendSpan(block_buf);
        ctx->block_offset_ = 0;
      }
    }
    if (!src_left) {
      break;
    }
  }
  return true;
}

bool CPDF_CryptoHandler::DecryptFinish(void* context, BinaryBuffer& dest_buf) {
  if (!context) {
    return false;
  }
  if (cipher_ == Cipher::kNone) {
    return true;
  }
  if (cipher_ == Cipher::kRC4) {
    FX_Free(context);
    return true;
  }
  auto* ctx = static_cast<AESCryptContext*>(context);
  if (ctx->block_offset_ == 16) {
    std::array<uint8_t, 16> block_buf;
    CRYPT_AESDecrypt(&ctx->context_, block_buf, ctx->block_);
    if (block_buf.back() < 16) {
      dest_buf.AppendSpan(pdfium::span(block_buf).first(
          static_cast<size_t>(16 - block_buf.back())));
    }
  }
  FX_Free(ctx);
  return true;
}

ByteString CPDF_CryptoHandler::Decrypt(uint32_t objnum,
                                       uint32_t gennum,
                                       const ByteString& str) {
  BinaryBuffer dest_buf;
  void* context = DecryptStart(objnum, gennum);
  DecryptStream(context, str.unsigned_span(), dest_buf);
  DecryptFinish(context, dest_buf);
  return ByteString(ByteStringView(dest_buf.GetSpan()));
}

size_t CPDF_CryptoHandler::DecryptGetSize(size_t src_size) {
  return cipher_ == Cipher::kAES ? src_size - 16 : src_size;
}

bool CPDF_CryptoHandler::IsCipherAES() const {
  return cipher_ == Cipher::kAES;
}

bool CPDF_CryptoHandler::DecryptObjectTree(RetainPtr<CPDF_Object> object) {
  if (!object) {
    return false;
  }

  struct MayBeSignature {
    RetainPtr<const CPDF_Dictionary> parent;
    RetainPtr<CPDF_Object> contents;
  };

  std::stack<MayBeSignature> may_be_sign_dictionaries;
  const uint32_t obj_num = object->GetObjNum();
  const uint32_t gen_num = object->GetGenNum();

  RetainPtr<CPDF_Object> object_to_decrypt = object;
  while (object_to_decrypt) {
    CPDF_NonConstObjectWalker walker(std::move(object_to_decrypt));
    while (RetainPtr<CPDF_Object> child = walker.GetNext()) {
      RetainPtr<const CPDF_Dictionary> parent_dict =
          walker.GetParent() ? walker.GetParent()->GetDict() : nullptr;
      if (walker.dictionary_key() == kContentsKey &&
          (parent_dict->KeyExist(kTypeKey) ||
           parent_dict->KeyExist(pdfium::form_fields::kFT))) {
        // This object may be contents of signature dictionary.
        // But now values of 'Type' and 'FT' of dictionary keys are encrypted,
        // and we can not check this.
        // Temporary skip it, to prevent signature corruption.
        // It will be decrypted on next interations, if this is not contents of
        // signature dictionary.
        may_be_sign_dictionaries.push(
            {std::move(parent_dict), std::move(child)});
        walker.SkipWalkIntoCurrentObject();
        continue;
      }
      // Strings decryption.
      if (child->IsString()) {
        // TODO(art-snake): Move decryption into the CPDF_String class.
        CPDF_String* str = child->AsMutableString();
        str->SetString(Decrypt(obj_num, gen_num, str->GetString()));
      }
      // Stream decryption.
      if (child->IsStream()) {
        // TODO(art-snake): Move decryption into the CPDF_Stream class.
        CPDF_Stream* stream = child->AsMutableStream();
        // EmbedPDF(baidu-large-attachment-64bit): wrap large file-backed
        // streams in an O(1)-memory seekable/streaming decrypting view instead
        // of materializing the entire stream in RAM.
        if (stream->IsFileBased() &&
            static_cast<FX_FILESIZE>(stream->GetRawSize()) >
                CPDF_Stream::kLazyFileStreamThreshold &&
            cipher_ != Cipher::kNone && stream->BackingView()) {
          const uint64_t raw_size = stream->GetRawSize();
          RetainPtr<IFX_SeekableReadStream> backing = stream->BackingView();
          if (cipher_ == Cipher::kAES || cipher_ == Cipher::kAES2) {
            const uint64_t aligned_size = raw_size - (raw_size % 16);
            if (aligned_size < 32) {
              stream->SetData({});
              continue;
            }
            std::array<uint8_t, 32> key_buf = {};
            if (RequiresPerObjectKeyDerivation(cipher_, key_len_)) {
              std::array<uint8_t, 48> key1 = {};
              PopulateKey(obj_num, gen_num, key1);
              fxcrt::Copy(ByteStringView("sAlT").unsigned_span(),
                          pdfium::span(key1).subspan(key_len_ + 5));
              std::array<uint8_t, 16> derived = {};
              CryptMd5Generate(pdfium::span(key1).first(key_len_ + 9), derived);
              fxcrt::Copy(derived, key_buf);
            } else {
              fxcrt::Copy(pdfium::span(encrypt_key_).first(key_len_), key_buf);
            }
            std::array<uint8_t, 32> tail = {};
            if (!backing->ReadBlockAtOffset(
                    tail, static_cast<FX_FILESIZE>(aligned_size - 32))) {
              stream->SetData({});
              continue;
            }
            CRYPT_aes_context aes_ctx = {};
            CRYPT_AESSetKey(&aes_ctx, pdfium::span(key_buf).first(key_len_));
            CRYPT_AESSetIV(&aes_ctx, pdfium::span(tail).first<16>());
            std::array<uint8_t, 16> last_pt = {};
            CRYPT_AESDecrypt(&aes_ctx, last_pt, pdfium::span(tail).subspan<16>());
            const size_t final_kept =
                last_pt.back() < 16 ? static_cast<size_t>(16 - last_pt.back())
                                    : 0;
            const uint64_t plaintext_size = (aligned_size - 32) + final_kept;
            if (plaintext_size == 0) {
              stream->SetData({});
            } else {
              stream->ReplaceFileViewAndLength(
                  pdfium::MakeRetain<AesCbcDecryptedSubStream>(
                      std::move(backing), key_buf, key_len_, plaintext_size));
            }
            continue;
          }

          // Cipher::kRC4
          std::array<uint8_t, 48> key1 = {};
          PopulateKey(obj_num, gen_num, key1);
          std::array<uint8_t, 16> realkey = {};
          CryptMd5Generate(pdfium::span(key1).first(key_len_ + 5), realkey);
          const size_t realkeylen = std::min(key_len_ + 5, realkey.size());
          stream->ReplaceFileViewAndLength(
              pdfium::MakeRetain<Rc4DecryptedSubStream>(
                  std::move(backing), realkey, realkeylen,
                  static_cast<FX_FILESIZE>(raw_size)));
          continue;
        }

        auto stream_access =
            pdfium::MakeRetain<CPDF_StreamAcc>(pdfium::WrapRetain(stream));
        stream_access->LoadAllDataRaw();

        if (IsCipherAES() && stream_access->GetSize() < 16) {
          stream->SetData({});
          continue;
        }

        BinaryBuffer decrypted_buf;
        decrypted_buf.EstimateSize(DecryptGetSize(stream_access->GetSize()));

        void* context = DecryptStart(obj_num, gen_num);
        bool decrypt_result =
            DecryptStream(context, stream_access->GetSpan(), decrypted_buf);
        decrypt_result &= DecryptFinish(context, decrypted_buf);
        if (decrypt_result) {
          stream->TakeData(decrypted_buf.DetachBuffer());
        } else {
          // Decryption failed, set the stream to empty
          stream->SetData({});
        }
      }
    }
    // Signature dictionaries check.
    while (!may_be_sign_dictionaries.empty()) {
      auto dict_and_contents = may_be_sign_dictionaries.top();
      may_be_sign_dictionaries.pop();
      if (!IsSignatureDictionary(dict_and_contents.parent)) {
        // This is not signature dictionary. Do decrypt its contents.
        object_to_decrypt = dict_and_contents.contents;
        break;
      }
    }
  }
  return true;
}

CPDF_CryptoHandler::CPDF_CryptoHandler(Cipher cipher,
                                       pdfium::span<const uint8_t> key)
    : key_len_(std::min<size_t>(key.size(), 32)), cipher_(cipher) {
  DCHECK(IsValidKeyLength(cipher, key.size()));

  if (cipher_ != Cipher::kNone) {
    fxcrt::Copy(key.first(key_len_), encrypt_key_);
  }
  if (cipher_ == Cipher::kAES) {
    aes_context_.reset(FX_Alloc(CRYPT_aes_context, 1));
  }
}

CPDF_CryptoHandler::~CPDF_CryptoHandler() = default;

void CPDF_CryptoHandler::PopulateKey(uint32_t objnum,
                                     uint32_t gennum,
                                     pdfium::span<uint8_t> key) const {
  fxcrt::Copy(pdfium::span(encrypt_key_).first(key_len_), key);
  key[key_len_ + 0] = (uint8_t)objnum;
  key[key_len_ + 1] = (uint8_t)(objnum >> 8);
  key[key_len_ + 2] = (uint8_t)(objnum >> 16);
  key[key_len_ + 3] = (uint8_t)gennum;
  key[key_len_ + 4] = (uint8_t)(gennum >> 8);
}
