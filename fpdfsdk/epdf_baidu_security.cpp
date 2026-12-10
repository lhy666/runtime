// Copyright 2026 Baidu Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "public/epdf_baidu_security.h"

#include <cstdlib>
#include <cstring>
#include <limits>
#include <sstream>
#include <string>
#include <utility>

#include "core/fpdfapi/parser/cpdf_array.h"
#include "core/fpdfapi/parser/cpdf_boolean.h"
#include "core/fpdfapi/parser/cpdf_crypto_handler.h"
#include "core/fpdfapi/parser/cpdf_dictionary.h"
#include "core/fpdfapi/parser/cpdf_document.h"
#include "core/fpdfapi/parser/cpdf_document_view_scope.h"
#include "core/fpdfapi/parser/cpdf_name.h"
#include "core/fpdfapi/parser/cpdf_number.h"
#include "core/fpdfapi/parser/cpdf_parser.h"
#include "core/fpdfapi/parser/cpdf_security_handler.h"
#include "core/fpdfapi/parser/cpdf_string.h"
#include "core/fxcrt/bytestring.h"
#include "core/fxcrt/data_vector.h"
#include "core/fxcrt/epdf_secure_random.h"
#include "core/fxcrt/retain_ptr.h"
#include "core/fxcrt/span.h"
#include "fpdfsdk/cpdfsdk_helpers.h"
#include "public/epdf_view.h"

namespace {

uint32_t BuildPermissions(uint32_t allowed_flags) {
  if (allowed_flags & EPDF_PERM_PRINT_HIGH) {
    allowed_flags |= EPDF_PERM_PRINT;
  }
  uint32_t p = allowed_flags;
  p &= 0xFFFFFFFCu;
  p |= 0xFFFFF0C0u;
  return p;
}

void* AllocOwnedJson(const std::string& json, unsigned long* out_size) {
  if (!out_size) {
    return nullptr;
  }
  *out_size = 0;
  if (json.empty() || json.size() > std::numeric_limits<unsigned long>::max()) {
    return nullptr;
  }
  void* buf = std::malloc(json.size() + 1);
  if (!buf) {
    return nullptr;
  }
  std::memcpy(buf, json.data(), json.size());
  static_cast<char*>(buf)[json.size()] = '\0';
  *out_size = static_cast<unsigned long>(json.size());
  return buf;
}

}  // namespace

FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_SetEncryptionEx(FPDF_DOCUMENT document,
                          FPDF_BYTESTRING user_password,
                          FPDF_BYTESTRING owner_password,
                          uint32_t allowed_flags,
                          int revision,
                          FPDF_BOOL encrypt_metadata) {
  if (!document || !owner_password || !*owner_password) {
    return 0;
  }
  CPDF_Document* doc = CPDFDocumentFromFPDFDocument(document);
  if (!doc) {
    return 0;
  }

  const int rev = (revision == 4) ? 4 : 6;
  const int32_t permissions = static_cast<int32_t>(BuildPermissions(allowed_flags));
  const ByteString owner_pwd(owner_password);
  const ByteString user_pwd(user_password ? user_password : "");

  auto encrypt_dict = doc->New<CPDF_Dictionary>();
  encrypt_dict->SetNewFor<CPDF_Name>("Filter", "Standard");
  encrypt_dict->SetNewFor<CPDF_Number>("V", rev == 4 ? 4 : 5);
  encrypt_dict->SetNewFor<CPDF_Number>("R", rev);
  encrypt_dict->SetNewFor<CPDF_Number>("Length", rev == 4 ? 128 : 256);
  encrypt_dict->SetNewFor<CPDF_Number>("P", permissions);
  encrypt_dict->SetNewFor<CPDF_Boolean>("EncryptMetadata",
                                        encrypt_metadata != 0);

  auto cf = encrypt_dict->SetNewFor<CPDF_Dictionary>("CF");
  auto std_cf = cf->SetNewFor<CPDF_Dictionary>("StdCF");
  std_cf->SetNewFor<CPDF_Name>("Type", "CryptFilter");
  std_cf->SetNewFor<CPDF_Name>("CFM", rev == 4 ? "AESV2" : "AESV3");
  std_cf->SetNewFor<CPDF_Name>("AuthEvent", "DocOpen");
  std_cf->SetNewFor<CPDF_Number>("Length", rev == 4 ? 16 : 32);
  encrypt_dict->SetNewFor<CPDF_Name>("StmF", "StdCF");
  encrypt_dict->SetNewFor<CPDF_Name>("StrF", "StdCF");

  auto handler = pdfium::MakeRetain<CPDF_SecurityHandler>();
  if (rev == 6) {
    if (!handler->OnCreateWithPasswords(encrypt_dict.Get(), user_pwd,
                                        owner_pwd)) {
      return 0;
    }
  } else {
    // AES-128 R=4 uses standard 16-byte /ID + OnCreate().
    DataVector<uint8_t> raw_id(16);
    if (!EPDF_FillSecureRandom(raw_id)) {
      return 0;
    }
    auto id_arr = doc->New<CPDF_Array>();
    id_arr->AppendNew<CPDF_String>(pdfium::span<const uint8_t>(raw_id),
                                   CPDF_String::DataType::kIsHex);
    id_arr->AppendNew<CPDF_String>(pdfium::span<const uint8_t>(raw_id),
                                   CPDF_String::DataType::kIsHex);
    handler->OnCreate(encrypt_dict.Get(), id_arr.Get(),
                      user_pwd.IsEmpty() ? owner_pwd : user_pwd);
  }

  CPDF_Document::PendingSecurity pending;
  pending.mode = CPDF_Document::PendingSecurityMode::kEncrypt;
  pending.encrypt_dict = std::move(encrypt_dict);
  pending.security_handler = std::move(handler);
  doc->SetPendingSecurity(std::move(pending));
  return 1;
}

FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_ClearPendingEncryption(FPDF_DOCUMENT document) {
  CPDF_Document* doc = CPDFDocumentFromFPDFDocument(document);
  if (!doc) {
    return 0;
  }
  doc->ClearPendingSecurity();
  return 1;
}

FPDF_EXPORT void* FPDF_CALLCONV
EPDFBaidu_GetEffectiveSecurityInfoToOwnedBuffer(FPDF_DOCUMENT document,
                                                unsigned long* out_size) {
  if (out_size) {
    *out_size = 0;
  }
  ScopedFPDFDocumentView doc_view(document);
  CPDF_Document* doc = CPDFDocumentFromFPDFDocument(document);
  if (!doc || !out_size) {
    return nullptr;
  }

  const CPDF_Parser* parser = doc->GetParser();
  const CPDF_SecurityHandler* parser_handler =
      parser ? parser->GetSecurityHandler() : nullptr;
  const CPDF_Dictionary* parser_encrypt =
      parser ? parser->GetEncryptDict().Get() : nullptr;
  const CPDF_Document::PendingSecurity* pending = doc->GetPendingSecurity();

  bool is_encrypted = parser_handler != nullptr;
  bool has_pending_change = false;
  const char* pending_mode = "none";
  int revision = parser_encrypt ? parser_encrypt->GetIntegerFor("R", 0) : 0;
  uint32_t permissions =
      parser_handler ? parser_handler->GetPermissions(/*get_owner_perms=*/false)
                     : 0xFFFFFFFFu;
  bool encrypt_metadata =
      parser_handler ? parser_handler->IsMetadataEncrypted() : true;

  if (pending) {
    if (pending->mode == CPDF_Document::PendingSecurityMode::kEncrypt) {
      has_pending_change = true;
      pending_mode = "encrypt";
      is_encrypted = true;
      revision = pending->encrypt_dict
                     ? pending->encrypt_dict->GetIntegerFor("R", 6)
                     : 6;
      permissions = pending->encrypt_dict
                        ? static_cast<uint32_t>(
                              pending->encrypt_dict->GetIntegerFor("P", -4))
                        : static_cast<uint32_t>(-4);
      encrypt_metadata =
          pending->encrypt_dict
              ? pending->encrypt_dict->GetBooleanFor("EncryptMetadata", true)
              : true;
    } else if (pending->mode == CPDF_Document::PendingSecurityMode::kRemove) {
      has_pending_change = true;
      pending_mode = "remove";
      is_encrypted = false;
      revision = 0;
      permissions = 0xFFFFFFFFu;
      encrypt_metadata = false;
    }
  }

  std::ostringstream os;
  os << "{\"isEncrypted\":" << (is_encrypted ? "true" : "false")
     << ",\"hasPendingChange\":" << (has_pending_change ? "true" : "false")
     << ",\"pendingMode\":\"" << pending_mode << "\""
     << ",\"revision\":" << revision
     << ",\"permissions\":" << static_cast<int32_t>(permissions)
     << ",\"encryptMetadata\":" << (encrypt_metadata ? "true" : "false") << "}";
  return AllocOwnedJson(os.str(), out_size);
}
