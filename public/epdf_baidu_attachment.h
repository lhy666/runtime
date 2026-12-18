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

// EmbedPDF(baidu-large-attachment-64bit): path-based streaming ingest,
// 64-bit extraction, and O(1) SHA-256 digest C APIs.
// Status codes returned by path-based attachment ingest/extract/digest APIs
// (aligned with EPDFAttachmentExtractStatus):
//   0 = success
//   1 = invalid argument / no embedded file stream
//   2 = encode or decode failed
//   3 = decoded size limit exceeded
//   4 = file I/O failed
//
// Stream a local file directly into |attachment| inside |document| using O(1)
// memory: reads |src_utf8_path| in 1 MiB chunks, computes MD5 & SHA-256 in one
// pass, samples the first 256 KiB to choose FlateDecode vs uncompressed
// passthrough, and attaches a self-deleting stream at |temp_utf8_path|.
// EmbedPDF(baidu-large-attachment-64bit): on macOS a passthrough stream may
// use a copy-on-write clone, in which case the digests cover the clone.
FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_AttachmentWriteFromPath(FPDF_DOCUMENT document,
                                  FPDF_ATTACHMENT attachment,
                                  FPDF_BYTESTRING src_utf8_path,
                                  FPDF_BYTESTRING temp_utf8_path,
                                  char* out_sha256_hex,
                                  unsigned long sha256_cap,
                                  int* out_status);

// Decode |attachment|'s embedded file stream directly to |dst_utf8_path| in
// 256 KiB chunks with O(1) memory, enforcing optional |max_decoded_bytes|
// (0 = unlimited) and optionally returning the decoded SHA-256 hex digest.
FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_AttachmentExtractToPath64(FPDF_ATTACHMENT attachment,
                                    FPDF_BYTESTRING dst_utf8_path,
                                    uint64_t max_decoded_bytes,
                                    uint64_t* out_size,
                                    char* out_sha256_hex,
                                    unsigned long sha256_cap,
                                    int* out_status);

// Compute the decoded SHA-256 hex digest of |attachment| in O(1) memory with
// zero temporary files, enforcing optional |max_decoded_bytes| (0 = unlimited).
FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_AttachmentDigestSha256(FPDF_ATTACHMENT attachment,
                                 uint64_t max_decoded_bytes,
                                 char* out_sha256_hex,
                                 unsigned long sha256_cap,
                                 int* out_status);

#ifdef __cplusplus
}  // extern "C"
#endif  // __cplusplus

#endif  // PUBLIC_EPDF_BAIDU_ATTACHMENT_H_
