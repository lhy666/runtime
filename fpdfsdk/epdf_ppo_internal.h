// Copyright 2026 Baidu Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef FPDFSDK_EPDF_PPO_INTERNAL_H_
#define FPDFSDK_EPDF_PPO_INTERNAL_H_

#include <stdint.h>

#include <map>

class CPDF_Document;

namespace epdf {

// Shared implementation for EPDFDoc_ImportPages() and
// EPDFBaidu_ImportPagesDetached(), returning the source-to-destination indirect
// object number mapping when |out_object_map| is non-null.
bool ImportPagesWithMap(CPDF_Document* dest,
                        CPDF_Document* src,
                        const int* page_indices,
                        unsigned long length,
                        int index,
                        const uint32_t* page_objnums,
                        std::map<uint32_t, uint32_t>* out_object_map);

}  // namespace epdf

#endif  // FPDFSDK_EPDF_PPO_INTERNAL_H_
