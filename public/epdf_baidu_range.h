// Copyright 2026 Baidu Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef PUBLIC_EPDF_BAIDU_RANGE_H_
#define PUBLIC_EPDF_BAIDU_RANGE_H_

#include <stdint.h>

// NOLINTNEXTLINE(build/include)
#include "epdf_layer.h"
// NOLINTNEXTLINE(build/include)
#include "fpdf_dataavail.h"
// NOLINTNEXTLINE(build/include)
#include "fpdfview.h"

#ifdef __cplusplus
extern "C" {
#endif  // __cplusplus

// Baidu Extension API: Non-poisoning HTTP Range incremental probing,
// validator-guarded shallow signature field inspection, and 64-bit native
// blocking-on-demand range streams backed by OS sparse cache files.

#define EPDF_BAIDU_RANGE_MODE_OPEN 0
#define EPDF_BAIDU_RANGE_MODE_PAGES 1
#define EPDF_BAIDU_RANGE_MODE_ANNOTATIONS 2

#define EPDF_BAIDU_RANGE_ERR_NONE 0
#define EPDF_BAIDU_RANGE_ERR_ABORTED 1
#define EPDF_BAIDU_RANGE_ERR_NETWORK 2
#define EPDF_BAIDU_RANGE_ERR_HTTP_STATUS 3
#define EPDF_BAIDU_RANGE_ERR_STALE_VALIDATOR 4
#define EPDF_BAIDU_RANGE_ERR_NO_RANGE_SUPPORT 5
#define EPDF_BAIDU_RANGE_ERR_SIZE_MISMATCH 6
#define EPDF_BAIDU_RANGE_ERR_IO 7
#define EPDF_BAIDU_RANGE_ERR_TIMEOUT 8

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

// Destroys a Range prober created by EPDFBaidu_RangeProberCreate() or
// EPDFBaidu_RangeProberCreateFromStream().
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

// Creates a 64-bit Range coordinator backed by an OS sparse cache file at
// UTF-8 |cache_file_path| for a remote PDF of |total_size| bytes using
// |chunk_size|-byte chunks. Returns nullptr on invalid arguments or I/O failure.
// When |out_already_populated| is non-null, writes TRUE if the cache already
// has all chunks populated, else FALSE.
FPDF_EXPORT void* FPDF_CALLCONV
EPDFBaidu_RangeCoordinatorCreate(FPDF_BYTESTRING cache_file_path,
                                 uint64_t total_size,
                                 unsigned int chunk_size,
                                 FPDF_BOOL* out_already_populated);

// Aborts any blocked readers/waiters on |coordinator| and waits for active
// waiter calls to exit before freeing the coordinator handle.
FPDF_EXPORT void FPDF_CALLCONV
EPDFBaidu_RangeCoordinatorDestroy(void* coordinator);

// Marks |coordinator| aborted with |error_code| (one of
// EPDF_BAIDU_RANGE_ERR_*) and wakes all blocked readers and request waiters.
FPDF_EXPORT void FPDF_CALLCONV
EPDFBaidu_RangeCoordinatorAbort(void* coordinator, int error_code);

// Switches |coordinator| between normal blocking-on-miss mode (|kept_only| =
// FALSE) and non-blocking kept-chunks-only mode (|kept_only| = TRUE) used for
// offline/corrupt rescue.
FPDF_EXPORT void FPDF_CALLCONV
EPDFBaidu_RangeCoordinatorSetKeptOnlyMode(void* coordinator,
                                          FPDF_BOOL kept_only);

// Blocks until a missing chunk-range request is queued for |coordinator| or
// until |coordinator| is aborted/destroyed. Returns TRUE when a request is
// dequeued into |out_request_id|, |out_offset|, and |out_length|; returns FALSE
// when aborted or invalid.
FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_RangeCoordinatorWaitForRequest(void* coordinator,
                                         uint64_t* out_request_id,
                                         uint64_t* out_offset,
                                         uint64_t* out_length);

// Writes |length| bytes at 64-bit |offset| into the sparse cache file of
// |coordinator|, marks every completely covered chunk as cached, and wakes any
// blocked readers.
FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_RangeCoordinatorWriteRange(void* coordinator,
                                     uint64_t offset,
                                     const void* buffer,
                                     unsigned int length);

// Reports a permanent fetch failure (|error_code| and optional |http_status|)
// for |request_id|, clears in-flight markers for that request, and wakes
// waiting readers so they return read failure cleanly.
FPDF_EXPORT void FPDF_CALLCONV
EPDFBaidu_RangeCoordinatorFailRequest(void* coordinator,
                                      uint64_t request_id,
                                      int error_code,
                                      int http_status);

// Atomically returns and clears the last recorded EPDF_BAIDU_RANGE_ERR_* code
// on |coordinator|, writing the associated HTTP status (or 0) to
// |out_http_status| when non-null.
FPDF_EXPORT int FPDF_CALLCONV
EPDFBaidu_RangeCoordinatorConsumeError(void* coordinator,
                                       int* out_http_status);

// Returns TRUE iff every chunk overlapping [offset, offset + length) is cached.
FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_RangeCoordinatorIsRangeCached(void* coordinator,
                                        uint64_t offset,
                                        uint64_t length);

// Outputs cached chunk count and total chunk count of |coordinator|.
FPDF_EXPORT void FPDF_CALLCONV
EPDFBaidu_RangeCoordinatorGetCachedStats(void* coordinator,
                                         uint64_t* out_cached_chunks,
                                         uint64_t* out_total_chunks);

// Reads |length| bytes at 64-bit |offset| from the sparse cache file only if
// all overlapping chunks are already cached (non-blocking).
FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_RangeCoordinatorReadCached(void* coordinator,
                                     uint64_t offset,
                                     void* out_buffer,
                                     unsigned int length);

// Returns a UTF-8 JSON array of merged missing chunk ranges inside
// [offset, offset + length) (bounded to |max_ranges| entries when > 0),
// allocated via malloc (free with EPDF_FreeBuffer()).
FPDF_EXPORT void* FPDF_CALLCONV
EPDFBaidu_RangeCoordinatorGetMissingRangesToOwnedBuffer(
    void* coordinator,
    uint64_t offset,
    uint64_t length,
    unsigned int max_ranges,
    unsigned long* out_size);

// Creates a 64-bit IFX_SeekableReadStream wrapper backed by |coordinator|.
// Destroy with EPDFBaidu_RangeStreamDestroy().
FPDF_EXPORT void* FPDF_CALLCONV
EPDFBaidu_RangeStreamCreate(void* coordinator);

// Releases a Range stream handle created by EPDFBaidu_RangeStreamCreate().
FPDF_EXPORT void FPDF_CALLCONV EPDFBaidu_RangeStreamDestroy(void* range_stream);

// Creates a non-blocking stateful Range prober over a 64-bit |range_stream|.
// Probing reads only already-cached chunks and records missing ranges without
// triggering blocking coordinator waits. Destroy with
// EPDFBaidu_RangeProberDestroy().
FPDF_EXPORT void* FPDF_CALLCONV
EPDFBaidu_RangeProberCreateFromStream(void* range_stream,
                                      FPDF_BYTESTRING password);

// Loads an FPDF_DOCUMENT synchronously over a 64-bit |range_stream| (blocking on
// cache miss unless kept-only mode or aborted).
FPDF_EXPORT FPDF_DOCUMENT FPDF_CALLCONV
EPDFBaidu_LoadCustomDocumentFromRangeStream(void* range_stream,
                                            FPDF_BYTESTRING password);

// Loads an immutable EPDF_BASE_DOCUMENT over a 64-bit |range_stream| (blocking
// on cache miss unless kept-only mode or aborted).
FPDF_EXPORT EPDF_BASE_DOCUMENT FPDF_CALLCONV
EPDFBaidu_LoadBaseDocumentFromRangeStream(void* range_stream,
                                          FPDF_BYTESTRING password);

#ifdef __cplusplus
}  // extern "C"
#endif  // __cplusplus

#endif  // PUBLIC_EPDF_BAIDU_RANGE_H_
