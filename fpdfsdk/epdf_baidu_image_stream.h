// Copyright 2026 Baidu Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef FPDFSDK_EPDF_BAIDU_IMAGE_STREAM_H_
#define FPDFSDK_EPDF_BAIDU_IMAGE_STREAM_H_

#include <stdint.h>

#include "core/fxcrt/retain_ptr.h"

class CPDF_Document;
class CPDF_Stream;

namespace epdf_baidu {

inline constexpr int kImageMimeUnsupported = 0;
inline constexpr int kImageMimePng = 1;
inline constexpr int kImageMimeJpeg = 2;

// Inspect PNG or JPEG header from a local file in O(1) memory without decoding
// pixel payloads.
bool SniffImageFile(const char* image_utf8_path,
                    int* out_mime_code,
                    int* out_width,
                    int* out_height);

// Stream a PNG or JPEG file from disk into indirect CPDF_Stream(s) backed by
// SelfDeletingFileStream at |temp_utf8_path| (and optional |smask_temp_utf8_path|
// when a PNG carries an alpha channel). Returns nullptr on failure and unlinks
// any temporary files created during the call.
RetainPtr<CPDF_Stream> CreateImageXObjectFromPath(
    CPDF_Document* doc,
    const char* image_utf8_path,
    const char* temp_utf8_path,
    const char* smask_temp_utf8_path,
    int* out_width,
    int* out_height,
    char* out_sha256_hex,
    unsigned long sha256_cap,
    int* out_status);

// Stream PNG or JPEG bytes from memory into indirect CPDF_Stream(s) backed by
// SelfDeletingFileStream at |temp_utf8_path| (and optional |smask_temp_utf8_path|).
RetainPtr<CPDF_Stream> CreateImageXObjectFromMemoryToTemp(
    CPDF_Document* doc,
    const uint8_t* image_data,
    unsigned long image_size,
    const char* temp_utf8_path,
    const char* smask_temp_utf8_path,
    int* out_width,
    int* out_height,
    int* out_status);

}  // namespace epdf_baidu

#endif  // FPDFSDK_EPDF_BAIDU_IMAGE_STREAM_H_
