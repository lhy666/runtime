// Copyright 2026 Baidu Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef PUBLIC_EPDF_BAIDU_DECORATIONS_H_
#define PUBLIC_EPDF_BAIDU_DECORATIONS_H_

#include <stdint.h>

// NOLINTNEXTLINE(build/include)
#include "fpdfview.h"

#ifdef __cplusplus
extern "C" {
#endif  // __cplusplus

// List all Optional Content Groups (OCGs) in /Root /OCProperties as a UTF-8
// JSON array ([{"objNum":N,"name":"...","visible":true}]). Caller frees with
// EPDF_FreeBuffer(). Returns NULL when no OCGs exist or on invalid input.
FPDF_EXPORT void* FPDF_CALLCONV
EPDFBaidu_OCGListToOwnedBuffer(FPDF_DOCUMENT doc, unsigned long* out_size);

// Ensure an OCG named |name| exists under /Root /OCProperties /OCGs and default
// viewing config /D, setting its visibility when newly created. Writes the
// indirect /OCG object number to |out_obj_num|. Returns non-zero on success.
FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_OCGEnsure(FPDF_DOCUMENT doc,
                    FPDF_BYTESTRING name,
                    FPDF_BOOL default_visible,
                    uint32_t* out_obj_num);

// Toggle visibility of OCG |ocg_obj_num| in /Root /OCProperties /D (/ON & /OFF).
FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_OCGSetVisible(FPDF_DOCUMENT doc,
                        uint32_t ocg_obj_num,
                        FPDF_BOOL visible);

// List native /Artifact and /PieceInfo page decorations on |page_index|
// (including external Adobe Acrobat / WPS decorations) as a UTF-8 JSON array
// in an owned buffer. Caller frees with EPDF_FreeBuffer().
FPDF_EXPORT void* FPDF_CALLCONV
EPDFBaidu_PageListDecorationsToOwnedBuffer(FPDF_DOCUMENT doc,
                                           int page_index,
                                           unsigned long* out_size);

// Shallow variant that inspects page /Resources /XObject /PieceInfo dicts
// without decoding /Contents streams (safe for lazy HTTP range loading).
FPDF_EXPORT void* FPDF_CALLCONV
EPDFBaidu_PageListDecorationsShallowToOwnedBuffer(FPDF_DOCUMENT doc,
                                                  int page_index,
                                                  unsigned long* out_size);

// Atomically apply or replace a native ISO 32000-1 /Artifact + Form XObject
// /PieceInfo decoration across |page_indices[0..page_count-1]| using COW
// content & resource updates (suitable for Undo/Redo dict capture).
// |image_data| / |image_size| optionally supplies raw PNG/JPEG bytes.
FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_PageSetDecorations(FPDF_DOCUMENT doc,
                             const int* page_indices,
                             uint32_t page_count,
                             FPDF_BYTESTRING spec_json,
                             const uint8_t* image_data,
                             unsigned long image_size);

// Streaming variant of EPDFBaidu_PageSetDecorations() that reads a PNG/JPEG
// image directly from |image_utf8_path| in O(1) memory and backs the shared
// PDF image XObject (and optional /SMask) with SelfDeletingFileStream temp
// files at |temp_utf8_path| / |smask_temp_utf8_path|.
FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_PageSetDecorationsFromPath(FPDF_DOCUMENT doc,
                                     const int* page_indices,
                                     uint32_t page_count,
                                     FPDF_BYTESTRING spec_json,
                                     FPDF_BYTESTRING image_utf8_path,
                                     FPDF_BYTESTRING temp_utf8_path,
                                     FPDF_BYTESTRING smask_temp_utf8_path,
                                     char* out_sha256_hex,
                                     unsigned long sha256_cap,
                                     int* out_status);

// Streaming variant of EPDFBaidu_PageSetDecorations() for in-memory image
// buffers that backs the shared PDF image XObject with SelfDeletingFileStream
// temp files at |temp_utf8_path| / |smask_temp_utf8_path|.
FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_PageSetDecorationsToTempPath(FPDF_DOCUMENT doc,
                                       const int* page_indices,
                                       uint32_t page_count,
                                       FPDF_BYTESTRING spec_json,
                                       const uint8_t* image_data,
                                       unsigned long image_size,
                                       FPDF_BYTESTRING temp_utf8_path,
                                       FPDF_BYTESTRING smask_temp_utf8_path,
                                       int* out_status);

// Remove native /Artifact and /PieceInfo decorations matching |kind_filter|
// ("watermark", "header-footer", "page-number", "background", or "*") across
// |page_indices[0..page_count-1]|, including external Acrobat/WPS marks.
FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_PageRemoveDecorations(FPDF_DOCUMENT doc,
                                const int* page_indices,
                                uint32_t page_count,
                                FPDF_BYTESTRING kind_filter);

#ifdef __cplusplus
}
#endif  // __cplusplus

#endif  // PUBLIC_EPDF_BAIDU_DECORATIONS_H_
