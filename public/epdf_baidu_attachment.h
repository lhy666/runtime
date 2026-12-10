// Copyright 2026 Baidu Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef PUBLIC_EPDF_BAIDU_ATTACHMENT_H_
#define PUBLIC_EPDF_BAIDU_ATTACHMENT_H_

#include <stdint.h>

// NOLINTNEXTLINE(build/include)
#include "fpdf_attachment.h"
// NOLINTNEXTLINE(build/include)
#include "fpdfview.h"

#ifdef __cplusplus
extern "C" {
#endif  // __cplusplus

// Open a streaming reader for |attachment|'s embedded file stream (/EF /UF or /EF
// /F). Caller must close with EPDFBaidu_AttachmentCloseReader().
FPDF_EXPORT void* FPDF_CALLCONV
EPDFBaidu_AttachmentOpenReader(FPDF_ATTACHMENT attachment);

// Read up to |cap| decoded bytes into |out_buf|. Sets |out_read| and |out_eof|.
// Returns FALSE only on invalid arguments or fatal decode error.
FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_AttachmentReadChunk(void* reader,
                              void* out_buf,
                              unsigned long cap,
                              unsigned long* out_read,
                              FPDF_BOOL* out_eof);

// Close and free |reader| returned by EPDFBaidu_AttachmentOpenReader().
FPDF_EXPORT void FPDF_CALLCONV
EPDFBaidu_AttachmentCloseReader(void* reader);

// Begin an O(1)-memory streaming Flate writer onto |attachment| inside
// |document|. Computes incremental MD5 (/CheckSum) and SHA-256 while
// compressing chunks with zlib deflate. Caller must call FinishWrite or
// AbortWrite.
FPDF_EXPORT void* FPDF_CALLCONV
EPDFBaidu_AttachmentBeginWrite(FPDF_DOCUMENT document,
                               FPDF_ATTACHMENT attachment);

// Feed |len| bytes from |data| into |writer|. Returns TRUE on success.
FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_AttachmentWriteChunk(void* writer,
                               const void* data,
                               unsigned long len);

// Finalize compression and commit the /EF stream & /Params onto the attachment.
// When |out_sha256_hex| is non-NULL and |sha256_cap| >= 65, writes the 64-char
// lowercase hex SHA-256 digest + NUL terminator of the uncompressed payload.
FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_AttachmentFinishWrite(void* writer,
                                char* out_sha256_hex,
                                unsigned long sha256_cap);

// Abort and destroy |writer| without mutating the attachment.
FPDF_EXPORT void FPDF_CALLCONV
EPDFBaidu_AttachmentAbortWrite(void* writer);

// Read the uncompressed 64-bit size from /Params /Size or stream /DL.
FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_AttachmentGetSize64(FPDF_ATTACHMENT attachment, uint64_t* out_size);

#ifdef __cplusplus
}  // extern "C"
#endif  // __cplusplus

#endif  // PUBLIC_EPDF_BAIDU_ATTACHMENT_H_
