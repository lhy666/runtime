// Copyright 2026 Baidu Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef PUBLIC_EPDF_BAIDU_SEARCH_H_
#define PUBLIC_EPDF_BAIDU_SEARCH_H_

// NOLINTNEXTLINE(build/include)
#include "epdf_text.h"
// NOLINTNEXTLINE(build/include)
#include "fpdf_text.h"
// NOLINTNEXTLINE(build/include)
#include "fpdfview.h"

#ifdef __cplusplus
extern "C" {
#endif  // __cplusplus

// Baidu Extension API: CTM-scaled effective font sizes in page geometry and
// native ICU full-text / regex search.

// Same contract as EPDFText_GetPageGeometry(), except |font_size| is scaled by
// the Y-axis norm of each glyph's effective page-space CTM (hypot(c, d)) when
// finite and positive, and |object_run| also splits when effective font size
// changes within a run. Leaves EPDFText_GetPageGeometry() untouched.
FPDF_EXPORT int FPDF_CALLCONV
EPDFBaidu_TextGetPageGeometry(FPDF_TEXTPAGE text_page,
                              int start_index,
                              int count,
                              EPDF_PAGE_CHAR_GEOMETRY* buffer);

// Executes literal or ICU regex search on |text_page| using JSON query:
// {"text":string,"regex":bool,"matchCase":bool,"matchDiacritics":bool,
//  "ignoreWhitespace":bool,"matchWidth":bool,"wholeWord":bool,"snippets":bool}.
// Returns a UTF-8 JSON buffer allocated via malloc (free with EPDF_FreeBuffer()):
// {"ok":true,"matches":[{"start":int,"count":int,"snippet":{...}}]} or
// {"ok":false,"issue":string,"message":string}.
FPDF_EXPORT void* FPDF_CALLCONV
EPDFBaidu_SearchPageToOwnedBuffer(FPDF_TEXTPAGE text_page,
                                  FPDF_BYTESTRING query_json,
                                  unsigned long* out_size);

#ifdef __cplusplus
}  // extern "C"
#endif  // __cplusplus

#endif  // PUBLIC_EPDF_BAIDU_SEARCH_H_
