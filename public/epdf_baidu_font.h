// Copyright 2026 Baidu Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef PUBLIC_EPDF_BAIDU_FONT_H_
#define PUBLIC_EPDF_BAIDU_FONT_H_

#include <stddef.h>
#include <stdint.h>

// NOLINTNEXTLINE(build/include)
#include "epdf_font.h"
// NOLINTNEXTLINE(build/include)
#include "fpdfview.h"

#ifdef __cplusplus
extern "C" {
#endif  // __cplusplus

// Register a memory font (.ttf, .otf, .woff, .woff2, .ttc, .otc) at
// |face_index| into the runtime font registry, returning a valid EPDF_FONT_ID
// or 0 on failure.
FPDF_EXPORT EPDF_FONT_ID FPDF_CALLCONV
EPDFBaidu_FontRegisterMemCollection64(FPDF_BYTESTRING family_name,
                                      int weight,
                                      int italic,
                                      const void* data_buf,
                                      size_t size,
                                      uint32_t face_index);

// Returns non-zero when the registered font carries color glyph tables
// (COLR/CPAL vector layers or CBDT/sbix color bitmaps).
FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_FontHasColorGlyphs(EPDF_FONT_ID font_id);

#ifdef __cplusplus
}
#endif  // __cplusplus

#endif  // PUBLIC_EPDF_BAIDU_FONT_H_
