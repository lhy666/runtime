// Copyright 2026 Baidu Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef PUBLIC_EPDF_BAIDU_PPO_H_
#define PUBLIC_EPDF_BAIDU_PPO_H_

#include <stdint.h>

// NOLINTNEXTLINE(build/include)
#include "fpdf_ppo.h"
// NOLINTNEXTLINE(build/include)
#include "fpdfview.h"

#ifdef __cplusplus
extern "C" {
#endif  // __cplusplus

// Enable or disable document-wide copy-on-write mode for page content
// regeneration, indirect /Contents arrays, /Resources dicts, and dirty Form
// XObjects. Eliminates /EPDFEditKeep workarounds.
FPDF_EXPORT void FPDF_CALLCONV
EPDFBaidu_DocumentSetContentCowMode(FPDF_DOCUMENT document, FPDF_BOOL enabled);

// Regenerate |page| content with copy-on-write protection active, restoring the
// prior COW flag afterwards.
FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_PageGenerateContentCow(FPDF_DOCUMENT document, FPDF_PAGE page);

// Import pages from |src_doc| into |dest_doc| with full detachment (safe to
// close |src_doc| immediately):
//   - Two-pass page reference mapping preserving forward cross-page links
//   - Shares the source's self-contained stream views (no stream bytes are
//     read; unfiltered ones are written as they are on save), materializes
//     streams over caller callbacks, and scrubs cross-document
//     CPDF_References
//   - Deduplicates immutable streams (fonts, images, ICC): by shared view,
//     else by SHA-256 for streams up to 16 MiB
//   - Strips stale /StructParents and /StructParent keys
//   - Migrates matching /Names /Dests, /Outlines bookmarks, and /OCProperties
FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_ImportPagesDetached(FPDF_DOCUMENT dest_doc,
                              FPDF_DOCUMENT src_doc,
                              const int* page_indices,
                              unsigned long length,
                              int index,
                              const uint32_t* page_objnums);

// Create a single-page blank PDF of size |width| x |height| points into an
// owned buffer released via EPDF_FreeBuffer().
FPDF_EXPORT void* FPDF_CALLCONV
EPDFBaidu_CreateBlankPdfWithPage(double width,
                                 double height,
                                 unsigned long* out_size);

// Export multiple pages in one deduplicated capture buffer sharing
// fonts/resources across all captured pages. Caller frees with
// EPDF_FreeBuffer().
FPDF_EXPORT void* FPDF_CALLCONV
EPDFBaidu_PagesExportRawToOwnedBuffer(FPDF_DOCUMENT document,
                                      const uint32_t* page_objnums,
                                      unsigned long count,
                                      unsigned long* out_size);

// Restore multiple pages previously captured by
// EPDFBaidu_PagesExportRawToOwnedBuffer() inside an open layer transaction.
FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_PagesImportRaw(FPDF_DOCUMENT document,
                         const void* capture,
                         unsigned long size);

// Enable or disable retaining live layer file-backed stream references
// (/LayerFileStreams) inside raw undo captures for local persistent sessions.
FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_LayerSetRetainFileStreamReferences(FPDF_DOCUMENT document,
                                             FPDF_BOOL enable);

// Compute a canonical SHA-256 hex digest of indirect dictionary |objnum| and
// the layer objects reachable through |deep_keys| (excluding |skip_keys|),
// followed by optional |suffix_utf8|, using O(1) memory for large file-backed
// streams instead of decompressing them into memory.
FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_DocDigestDictCanonicalSha256(FPDF_DOCUMENT document,
                                       uint32_t objnum,
                                       FPDF_BYTESTRING deep_keys,
                                       FPDF_BYTESTRING skip_keys,
                                       FPDF_BYTESTRING suffix_utf8,
                                       char* out_sha256_hex,
                                       unsigned long sha256_cap);

#ifdef __cplusplus
}  // extern "C"
#endif  // __cplusplus

#endif  // PUBLIC_EPDF_BAIDU_PPO_H_
