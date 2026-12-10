// Copyright 2026 Baidu Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CORE_FXCRT_EPDF_BAIDU_ICU_SEARCH_H_
#define CORE_FXCRT_EPDF_BAIDU_ICU_SEARCH_H_

#include <stdint.h>

#include <string>
#include <string_view>
#include <vector>

#include "core/fxcrt/bytestring.h"

namespace epdf_baidu {

struct SearchOptions {
  std::u16string pattern;
  bool is_regex = false;
  bool match_case = false;
  bool match_diacritics = false;
  bool ignore_whitespace = false;
  bool match_width = false;
  bool whole_word = false;
  bool include_snippets = false;
};

struct SearchSnippetResult {
  ByteString before_utf8;
  ByteString match_utf8;
  ByteString after_utf8;
};

struct SearchMatchResult {
  uint32_t text_start = 0;
  uint32_t text_count = 0;
  SearchSnippetResult snippet;
};

struct SearchExecutionResult {
  bool ok = true;
  ByteString error_issue;
  ByteString error_message;
  std::vector<SearchMatchResult> matches;
};

// Executes literal or ICU regex search over already `toPageText`-normalized
// UTF-16 `page_text` with full `SEARCH_FOLD_VERSION = 2` parity.
SearchExecutionResult ExecuteIcuPageSearch(std::u16string_view page_text,
                                           const SearchOptions& options);

}  // namespace epdf_baidu

#endif  // CORE_FXCRT_EPDF_BAIDU_ICU_SEARCH_H_
