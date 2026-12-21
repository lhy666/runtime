// Copyright 2026 Baidu Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef PUBLIC_EPDF_BAIDU_FILE_H_
#define PUBLIC_EPDF_BAIDU_FILE_H_

#include <stdint.h>

// NOLINTNEXTLINE(build/include)
#include "epdf_layer.h"
// NOLINTNEXTLINE(build/include)
#include "epdf_save.h"
// NOLINTNEXTLINE(build/include)
#include "fpdfview.h"

#ifdef __cplusplus
extern "C" {
#endif  // __cplusplus

// Baidu Extension API: 64-bit UTF-8 file path base loading, saving, and
// byte-range digest helpers bypassing 32-bit FPDF_FILEACCESS m_FileLen limits
// (including Windows LLP64 unsigned long).

// Loads an immutable base document directly from a UTF-8 |file_path| using
// PDFium's 64-bit CFX_FileAccessStream (supporting files > 4 GiB).
FPDF_EXPORT EPDF_BASE_DOCUMENT FPDF_CALLCONV
EPDFBaidu_LoadBaseDocumentFromPath(FPDF_BYTESTRING file_path,
                                   FPDF_BYTESTRING password);

// Saves |document| via EPDF_SaveAsCopyEx directly to a UTF-8 |file_path| in
// 64-bit chunks without marshaling through JS/WASM buffers.
FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_SaveAsCopyToPathEx(FPDF_DOCUMENT document,
                             FPDF_BYTESTRING file_path,
                             FPDF_DWORD flags,
                             int* out_status);

// Loads an immutable base document over |file_access| like
// EPDF_LoadBaseDocument(), except that streams larger than 64 KiB stay views
// over |file_access| instead of being copied into memory when parsed, so the
// base cache never holds their bytes. The caller keeps |file_access| and its
// callbacks valid until the base, every layer over it and every document
// sharing its streams are closed.
FPDF_EXPORT EPDF_BASE_DOCUMENT FPDF_CALLCONV
EPDFBaidu_LoadBaseDocumentRetained(FPDF_FILEACCESS* file_access,
                                   FPDF_BYTESTRING password);

// Loads a document over |file_access| like FPDF_LoadCustomDocument(), except
// that streams larger than 64 KiB stay views over |file_access| instead of
// being copied into memory when parsed. The caller keeps |file_access| and its
// callbacks valid until the document and every document sharing its streams
// (EPDFBaidu_ImportPagesDetached() copies) are closed.
FPDF_EXPORT FPDF_DOCUMENT FPDF_CALLCONV
EPDFBaidu_LoadCustomDocumentRetained(FPDF_FILEACCESS* file_access,
                                     FPDF_BYTESTRING password);

// Saves |layer|'s layer artifact via EPDFLayer_SaveLayerArtifactEx directly to
// a UTF-8 |file_path|.
FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_SaveLayerArtifactToPathEx(FPDF_DOCUMENT layer,
                                    FPDF_BYTESTRING file_path,
                                    int* out_status,
                                    FPDF_BOOL* out_changed_since_load);

// Saves |layer|'s delta revision via EPDFLayer_SaveLayerDeltaEx directly to a
// UTF-8 |file_path|. When |append| is non-zero, opens the target in append
// binary mode so a CoW-cloned base file receives only the appended delta tail.
FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_SaveLayerDeltaToPathEx(FPDF_DOCUMENT layer,
                                 FPDF_BYTESTRING file_path,
                                 FPDF_BOOL append,
                                 int* out_status,
                                 FPDF_BOOL* out_changed_since_load);

// Digests two byte ranges [range[0], range[0]+range[1]) and
// [range[2], range[2]+range[3]) directly from UTF-8 |file_path| in 256 KiB
// chunks using EPDF_DIGEST_* |algorithm|. |range| must point to 4 uint64_t
// elements.
FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_SigDigestPathRange(FPDF_BYTESTRING file_path,
                             const uint64_t* range,
                             int algorithm,
                             void* out_digest,
                             unsigned long* inout_len);

#ifdef __cplusplus
}  // extern "C"
#endif  // __cplusplus

#endif  // PUBLIC_EPDF_BAIDU_FILE_H_
