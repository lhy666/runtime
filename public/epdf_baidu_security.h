// Copyright 2026 Baidu Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef PUBLIC_EPDF_BAIDU_SECURITY_H_
#define PUBLIC_EPDF_BAIDU_SECURITY_H_

#include <stdint.h>

// NOLINTNEXTLINE(build/include)
#include "fpdfview.h"

#ifdef __cplusplus
extern "C" {
#endif  // __cplusplus

// Baidu Extension API: extended encryption (R4/R6 + EncryptMetadata),
// transactional pending security clear, and real-time effective security state.

// Sets pending encryption on |document|. Supports |revision| 6 (AES-256) and 4
// (AES-128), with explicit |encrypt_metadata| flag. Stored on CPDF_Document
// and snapshotted inside CPDF_LayerTransaction.
FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_SetEncryptionEx(FPDF_DOCUMENT document,
                          FPDF_BYTESTRING user_password,
                          FPDF_BYTESTRING owner_password,
                          uint32_t allowed_flags,
                          int revision,
                          FPDF_BOOL encrypt_metadata);

// Clears any pending encryption/decryption override on |document|.
FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_ClearPendingEncryption(FPDF_DOCUMENT document);

// Returns UTF-8 JSON describing the effective security state (combining loaded
// encryption with pending transaction changes):
// {"isEncrypted":bool,"hasPendingChange":bool,"pendingMode":"none"|"encrypt"|"remove",
//  "revision":int,"permissions":int,"encryptMetadata":bool}.
// Free with EPDF_FreeBuffer().
FPDF_EXPORT void* FPDF_CALLCONV
EPDFBaidu_GetEffectiveSecurityInfoToOwnedBuffer(FPDF_DOCUMENT document,
                                                unsigned long* out_size);

#ifdef __cplusplus
}  // extern "C"
#endif  // __cplusplus

#endif  // PUBLIC_EPDF_BAIDU_SECURITY_H_
