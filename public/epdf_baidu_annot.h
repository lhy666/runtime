// Copyright 2026 Baidu Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef PUBLIC_EPDF_BAIDU_ANNOT_H_
#define PUBLIC_EPDF_BAIDU_ANNOT_H_

// NOLINTNEXTLINE(build/include)
#include "fpdf_annot.h"
// NOLINTNEXTLINE(build/include)
#include "fpdfview.h"

#ifdef __cplusplus
extern "C" {
#endif  // __cplusplus

// Generate a FreeText annotation's appearance stream and optionally fit its
// box height in a single C++ pass (top-left anchored, clamped to minimum font
// bounds, and honoring |trim_floor_height| when positive). Returns zero on
// failure.
FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_FreeTextGenerateAndFit(FPDF_ANNOTATION annot,
                                 FPDF_BOOL fit_height,
                                 float trim_floor_height);

// Update an annotation's /CA opacity and its /AP /N opacity wrapper in place
// (e.g. for TEXT note custom artwork or STAMP forms) without scratch PDFs.
FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_AnnotSetOpacity(FPDF_ANNOTATION annot, float opacity);

// Store binary metadata for |key| inside /EMBD_Metadata as an indirect stream
// (instead of hex strings). Passing NULL or size == 0 removes |key|.
FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_AnnotSetBinaryStreamMeta(FPDF_ANNOTATION annot,
                                   FPDF_BYTESTRING key,
                                   const void* data,
                                   unsigned long size);

// Read binary metadata stream for |key| from /EMBD_Metadata into a buffer
// owned by the caller (free with EPDF_FreeBuffer()). Returns NULL if missing.
FPDF_EXPORT void* FPDF_CALLCONV
EPDFBaidu_AnnotGetBinaryStreamMetaToOwnedBuffer(FPDF_ANNOTATION annot,
                                                FPDF_BYTESTRING key,
                                                unsigned long* out_size);

// Generate/refresh a Redact annotation's normal/rollover/down/RO appearances
// directly in C++, including centered/fitted /OverlayText labels.
FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_RedactGenerateAppearance(FPDF_ANNOTATION annot);

#ifdef __cplusplus
}
#endif  // __cplusplus

#endif  // PUBLIC_EPDF_BAIDU_ANNOT_H_
