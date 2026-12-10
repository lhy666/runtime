// Copyright 2026 Baidu Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "public/epdf_baidu_font.h"

#include <stddef.h>
#include <stdint.h>

#include "core/fxcrt/bytestring.h"
#include "core/fxcrt/compiler_specific.h"
#include "core/fxcrt/span.h"
#include "core/fxge/cfx_fontregistry.h"

FPDF_EXPORT EPDF_FONT_ID FPDF_CALLCONV
EPDFBaidu_FontRegisterMemCollection64(FPDF_BYTESTRING family_name,
                                      int weight,
                                      int italic,
                                      const void* data_buf,
                                      size_t size,
                                      uint32_t face_index) {
  if (!data_buf || size == 0) {
    return CFX_FontRegistry::kInvalidFontId;
  }

  ByteString font_family_name(family_name ? family_name : "");
  // SAFETY: required from caller.
  auto font_data =
      UNSAFE_BUFFERS(pdfium::span(static_cast<const uint8_t*>(data_buf), size));
  return CFX_FontRegistry::RegisterMemoryFontCollection(
      font_family_name, weight, italic, font_data, face_index);
}

FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_FontHasColorGlyphs(EPDF_FONT_ID font_id) {
  return CFX_FontRegistry::HasColorGlyphs(font_id) ? 1 : 0;
}
