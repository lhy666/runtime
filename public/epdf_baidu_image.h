// Copyright 2026 Baidu Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef PUBLIC_EPDF_BAIDU_IMAGE_H_
#define PUBLIC_EPDF_BAIDU_IMAGE_H_

#include <stddef.h>
#include <stdint.h>

// NOLINTNEXTLINE(build/include)
#include "fpdfview.h"

#ifdef __cplusplus
extern "C" {
#endif  // __cplusplus

// Baidu Extension API: lossless native-resolution page image extraction and
// vector-clipped stamp image editing with /PieceInfo state persistence.

// Extracts decoded RGBA8 pixels of |image_object| directly at native pixel
// resolution (when max_side == 0) or proportionally capped at |max_side|,
// without creating any scratch document or mutating |image_object|.
// Set |mirror_vertical| to TRUE to flip rows vertically (e.g. mirrored CTM).
// Caller must free returned buffer via EPDF_FreeBuffer().
FPDF_EXPORT void* FPDF_CALLCONV
EPDFBaidu_ImageObjExtractRgbaToOwnedBuffer(FPDF_DOCUMENT document,
                                           FPDF_PAGE page,
                                           FPDF_PAGEOBJECT image_object,
                                           unsigned long max_side,
                                           FPDF_BOOL mirror_vertical,
                                           int* out_width,
                                           int* out_height,
                                           unsigned long* out_size);

// Extracts decoded PNG bytes of |image_object| directly at native pixel
// resolution (when max_side == 0) or proportionally capped at |max_side|,
// without creating any scratch document or mutating |image_object|.
// Caller must free returned buffer via EPDF_FreeBuffer().
FPDF_EXPORT void* FPDF_CALLCONV
EPDFBaidu_ImageObjExtractPngToOwnedBuffer(FPDF_DOCUMENT document,
                                          FPDF_PAGE page,
                                          FPDF_PAGEOBJECT image_object,
                                          unsigned long max_side,
                                          FPDF_BOOL mirror_vertical,
                                          int* out_width,
                                          int* out_height,
                                          unsigned long* out_size);

// Applies non-destructive vector crop, shape clip path, flip, corner radius,
// and edge feathering (/SMask) to a stamp annotation's /AP /N while keeping a
// reference to the untouched original drawing Form XObject and storing metadata
// under /PieceInfo /BaiduImageEdit /Private.
FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_AnnotApplyVectorImageEdit(FPDF_DOCUMENT document,
                                    FPDF_ANNOTATION annot,
                                    FPDF_BYTESTRING edit_json);

// Resets a vector-edited stamp annotation back to its original uncropped
// drawing Form XObject.
FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_AnnotResetVectorImageEdit(FPDF_DOCUMENT document,
                                    FPDF_ANNOTATION annot);

// Reads the UTF-8 JSON edit state stored in /PieceInfo /BaiduImageEdit
// /Private on |annot|'s appearance drawing Form XObject.
// Caller must free returned buffer via EPDF_FreeBuffer().
FPDF_EXPORT void* FPDF_CALLCONV
EPDFBaidu_AnnotGetVectorImageEditToOwnedBuffer(FPDF_ANNOTATION annot,
                                               unsigned long* out_size);

// Extracts full-resolution PNG pixels of |annot|'s underlying original image
// (bypassing any current crop/shape/flip vector transform) without the 3000px
// cap or a scratch JS document.
// Caller must free returned buffer via EPDF_FreeBuffer().
FPDF_EXPORT void* FPDF_CALLCONV
EPDFBaidu_AnnotExtractVectorImageOriginalPngToOwnedBuffer(
    FPDF_DOCUMENT document,
    FPDF_ANNOTATION annot,
    int* out_width,
    int* out_height,
    unsigned long* out_size);

// Inspect a local PNG/JPEG file's header in O(1) memory without decoding pixels.
// |out_mime_code| receives 1 for PNG, 2 for JPEG, or 0 if unsupported.
FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_ImageSniffPath(FPDF_BYTESTRING image_utf8_path,
                         int* out_mime_code,
                         int* out_width,
                         int* out_height);

// Stream a local PNG/JPEG file directly into a canonical stamp drawing Form
// XObject inside |document| backed by SelfDeletingFileStream temp files.
// Returns the new Form XObject indirect object number, or 0 on failure.
FPDF_EXPORT unsigned int FPDF_CALLCONV
EPDFBaidu_DocImportImageDrawingFromPath(FPDF_DOCUMENT document,
                                        FPDF_BYTESTRING image_utf8_path,
                                        FPDF_BYTESTRING temp_utf8_path,
                                        FPDF_BYTESTRING smask_temp_utf8_path,
                                        int* out_width,
                                        int* out_height,
                                        char* out_sha256_hex,
                                        unsigned long sha256_cap,
                                        int* out_status);

// Stream in-memory PNG/JPEG bytes into a canonical stamp drawing Form XObject
// inside |document| backed by SelfDeletingFileStream temp files.
// Returns the new Form XObject indirect object number, or 0 on failure.
FPDF_EXPORT unsigned int FPDF_CALLCONV
EPDFBaidu_DocImportImageDrawingToTempPath(FPDF_DOCUMENT document,
                                          const uint8_t* image_data,
                                          unsigned long image_size,
                                          FPDF_BYTESTRING temp_utf8_path,
                                          FPDF_BYTESTRING smask_temp_utf8_path,
                                          int* out_width,
                                          int* out_height,
                                          int* out_status);

#ifdef __cplusplus
}  // extern "C"
#endif  // __cplusplus

#endif  // PUBLIC_EPDF_BAIDU_IMAGE_H_
