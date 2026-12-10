// Copyright 2026 Baidu Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef PUBLIC_EPDF_BAIDU_RANGE_H_
#define PUBLIC_EPDF_BAIDU_RANGE_H_

// NOLINTNEXTLINE(build/include)
#include "fpdf_dataavail.h"
// NOLINTNEXTLINE(build/include)
#include "fpdfview.h"

#ifdef __cplusplus
extern "C" {
#endif  // __cplusplus

// Baidu Extension API: Non-poisoning HTTP Range incremental probing and
// validator-guarded shallow signature field inspection.

#define EPDF_BAIDU_RANGE_MODE_OPEN 0
#define EPDF_BAIDU_RANGE_MODE_PAGES 1
#define EPDF_BAIDU_RANGE_MODE_ANNOTATIONS 2

// Clears transient read/unavailable-data error flags on |document|'s
// CPDF_ReadValidator so subsequent reads after fetching missing Range chunks do
// not stay poisoned. Returns TRUE when a validator was present and reset.
FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_DocumentResetReadErrors(FPDF_DOCUMENT document);

// Creates a persistent stateful Range prober wrapping |file_avail|,
// |file_access|, and optional |password|. Caller owns the returned handle and
// must destroy it via EPDFBaidu_RangeProberDestroy().
FPDF_EXPORT void* FPDF_CALLCONV
EPDFBaidu_RangeProberCreate(FX_FILEAVAIL* file_avail,
                            FPDF_FILEACCESS* file_access,
                            FPDF_BYTESTRING password);

// Advances |prober| without poisoning on unavailable ranges.
// |mode| is one of EPDF_BAIDU_RANGE_MODE_*.
// Returns a UTF-8 JSON buffer allocated via malloc (free with EPDF_FreeBuffer()):
// {"status":"ready"|"need_ranges"|"error","linearized":-1|0|1,"pageCount":N,"ranges":[{"offset":...,"length":...}]}.
FPDF_EXPORT void* FPDF_CALLCONV
EPDFBaidu_RangeProberAdvanceToOwnedBuffer(void* prober,
                                          int mode,
                                          const int* target_pages,
                                          unsigned long target_page_count,
                                          unsigned long max_fruitless_pages,
                                          unsigned long* out_size);

// Destroys a Range prober created by EPDFBaidu_RangeProberCreate().
FPDF_EXPORT void FPDF_CALLCONV EPDFBaidu_RangeProberDestroy(void* prober);

// Shallowly scans Catalog /Perms, /AcroForm /SigFlags, and /Fields (without
// full revision digest scanning), using CPDF_ReadValidator::ScopedSession when
// available so partial Range reads never poison |document|.
// Returns a UTF-8 JSON buffer allocated via malloc (free with EPDF_FreeBuffer()).
FPDF_EXPORT void* FPDF_CALLCONV
EPDFBaidu_ProbeSignatureFieldsShallowToOwnedBuffer(
    FPDF_DOCUMENT document,
    FPDF_BOOL include_unsigned_widgets,
    unsigned long* out_size);

#ifdef __cplusplus
}  // extern "C"
#endif  // __cplusplus

#endif  // PUBLIC_EPDF_BAIDU_RANGE_H_
