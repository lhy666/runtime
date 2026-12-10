// Copyright 2026 Baidu Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "core/fxcrt/epdf_baidu_icu_search.h"

#include <algorithm>
#include <array>
#include <string>
#include <vector>

#include "core/fxcrt/fx_string.h"
#include "core/fxcrt/widestring.h"
#include "third_party/icu/source/common/unicode/locid.h"
#include "third_party/icu/source/common/unicode/normalizer2.h"
#include "third_party/icu/source/common/unicode/uchar.h"
#include "third_party/icu/source/common/unicode/unistr.h"
#include "third_party/icu/source/common/unicode/utf16.h"
#include "third_party/icu/source/i18n/unicode/regex.h"

namespace epdf_baidu {
namespace {

constexpr size_t kSnippetContextUnits = 48;
constexpr int32_t kRegexTimeLimitUnits = 500;

struct FoldedTextData {
  std::u16string folded;
  std::vector<uint32_t> map;
  std::u16string_view original;
};

bool IsNoncharacter(UChar32 cp) {
  return (cp >= 0xFDD0 && cp <= 0xFDEF) || (cp >= 0 && (cp & 0xFFFE) == 0xFFFE);
}

bool IsJsWhitespace(UChar32 cp) {
  if (cp == 0x0020 || (cp >= 0x0009 && cp <= 0x000D) || cp == 0x00A0 ||
      cp == 0x1680 || (cp >= 0x2000 && cp <= 0x200A) || cp == 0x2028 ||
      cp == 0x2029 || cp == 0x202F || cp == 0x205F || cp == 0x3000) {
    return true;
  }
  return u_isUWhiteSpace(cp);
}

bool IsIgnorable(UChar32 cp) {
  if (cp == '\t' || cp == '\n' || cp == '\v' || cp == '\f' || cp == '\r') {
    return false;
  }
  if (IsNoncharacter(cp)) {
    return true;
  }
  const int8_t cat = u_charType(cp);
  return cat == U_FORMAT_CHAR || cat == U_CONTROL_CHAR;
}

bool IsCombiningMark(UChar32 cp) {
  const uint32_t mask = U_MASK(u_charType(cp));
  return (mask & U_GC_M_MASK) != 0;
}

bool IsWordCodePoint(UChar32 cp) {
  if (cp == '_') {
    return true;
  }
  const uint32_t mask = U_MASK(u_charType(cp));
  return (mask & (U_GC_L_MASK | U_GC_N_MASK)) != 0;
}

bool IsWidthForm(UChar32 cp) {
  return (cp >= 0xFF01 && cp <= 0xFFEF) || cp == 0x3000;
}

uint32_t CodePointUnitsAt(std::u16string_view text, uint32_t index) {
  if (index >= text.size()) {
    return 0;
  }
  if (U16_IS_LEAD(text[index]) && index + 1 < text.size() &&
      U16_IS_TRAIL(text[index + 1])) {
    return 2;
  }
  return 1;
}

bool WordBefore(std::u16string_view text, uint32_t index) {
  if (index == 0 || index > text.size()) {
    return false;
  }
  uint32_t pos = index;
  UChar32 cp = 0;
  U16_PREV(text.data(), 0, pos, cp);
  return IsWordCodePoint(cp);
}

bool WordAt(std::u16string_view text, uint32_t index) {
  if (index >= text.size()) {
    return false;
  }
  uint32_t pos = index;
  UChar32 cp = 0;
  U16_NEXT(text.data(), pos, text.size(), cp);
  return IsWordCodePoint(cp);
}

void AppendCodePoint(std::u16string* out, UChar32 cp) {
  if (cp <= 0xFFFF) {
    out->push_back(static_cast<char16_t>(cp));
  } else {
    out->push_back(static_cast<char16_t>(U16_LEAD(cp)));
    out->push_back(static_cast<char16_t>(U16_TRAIL(cp)));
  }
}

void AppendCompatFallback(UChar32 cp, std::u16string* out) {
  // Hangul Compatibility Jamo (U+3131..U+314E consonants -> Lead Jamo; U+314F..U+3163 vowels -> Medial).
  static constexpr std::array<char16_t, 30> kCompatConsonants = {
      0x1100, 0x1101, 0x11AA, 0x1102, 0x11AC, 0x11AD, 0x1103, 0x1104, 0x1105,
      0x11B0, 0x11B1, 0x11B2, 0x11B3, 0x11B4, 0x11B5, 0x111A, 0x1106, 0x1107,
      0x1108, 0x11B9, 0x1109, 0x110A, 0x110B, 0x110C, 0x110D, 0x110E, 0x110F,
      0x1110, 0x1111, 0x1112,
  };
  if (cp >= 0x3131 && cp <= 0x314E) {
    out->push_back(kCompatConsonants[static_cast<size_t>(cp - 0x3131)]);
    return;
  }
  if (cp >= 0x314F && cp <= 0x3163) {
    out->push_back(static_cast<char16_t>(0x1161 + (cp - 0x314F)));
    return;
  }

  // Fullwidth ASCII variants U+FF01..U+FF5E
  if (cp >= 0xFF01 && cp <= 0xFF5E) {
    out->push_back(static_cast<char16_t>(cp - 0xFEE0));
    return;
  }

  // Halfwidth Hangul Jamo U+FFA1..U+FFBE -> Compat Consonants -> NFD Jamo
  if (cp >= 0xFFA1 && cp <= 0xFFBE) {
    AppendCompatFallback(0x3131 + (cp - 0xFFA1), out);
    return;
  }
  if (cp >= 0xFFC2 && cp <= 0xFFC7) {
    AppendCompatFallback(0x314F + (cp - 0xFFC2), out);
    return;
  }
  if (cp >= 0xFFCA && cp <= 0xFFCF) {
    AppendCompatFallback(0x3155 + (cp - 0xFFCA), out);
    return;
  }
  if (cp >= 0xFFD2 && cp <= 0xFFD7) {
    AppendCompatFallback(0x315B + (cp - 0xFFD2), out);
    return;
  }
  if (cp >= 0xFFDA && cp <= 0xFFDC) {
    AppendCompatFallback(0x3161 + (cp - 0xFFDA), out);
    return;
  }

  // Halfwidth Katakana U+FF61..U+FF9F
  static constexpr std::array<char16_t, 63> kHalfwidthKatakana = {
      0x3002, 0x300C, 0x300D, 0x3001, 0x30FB, 0x30F2, 0x30A1, 0x30A3, 0x30A5,
      0x30A7, 0x30A9, 0x30E3, 0x30E5, 0x30E7, 0x30C3, 0x30FC, 0x30A2, 0x30A4,
      0x30A6, 0x30A8, 0x30AA, 0x30AB, 0x30AD, 0x30AF, 0x30B1, 0x30B3, 0x30B5,
      0x30B7, 0x30B9, 0x30BB, 0x30BD, 0x30BF, 0x30C1, 0x30C4, 0x30C6, 0x30C8,
      0x30CA, 0x30CB, 0x30CC, 0x30CD, 0x30CE, 0x30CF, 0x30D2, 0x30D5, 0x30D8,
      0x30DB, 0x30DE, 0x30DF, 0x30E0, 0x30E1, 0x30E2, 0x30E4, 0x30E6, 0x30E8,
      0x30E9, 0x30EA, 0x30EB, 0x30EC, 0x30ED, 0x30EF, 0x30F3, 0x3099, 0x309A,
  };
  if (cp >= 0xFF61 && cp <= 0xFF9F) {
    out->push_back(kHalfwidthKatakana[static_cast<size_t>(cp - 0xFF61)]);
    return;
  }

  switch (cp) {
    case 0x00A0:
    case 0x3000:
    case 0x202F:
    case 0x205F:
      out->push_back(u' ');
      return;
    case 0x00A8:
      out->append(u" \u0308");
      return;
    case 0x00AF:
    case 0xFFE3:
      out->append(u" \u0304");
      return;
    case 0x00B2:
    case 0x2072:
    case 0x2082:
      out->push_back(u'2');
      return;
    case 0x00B3:
    case 0x2073:
    case 0x2083:
      out->push_back(u'3');
      return;
    case 0x00B4:
      out->append(u" \u0301");
      return;
    case 0x00B5:
      out->push_back(0x03BC);
      return;
    case 0x00B8:
      out->append(u" \u0327");
      return;
    case 0x00B9:
    case 0x2071:
    case 0x2081:
      out->push_back(u'1');
      return;
    case 0x00BC:
      out->append(u"1\u20444");
      return;
    case 0x00BD:
      out->append(u"1\u20442");
      return;
    case 0x00BE:
      out->append(u"3\u20444");
      return;
    case 0x0132:
      out->append(u"IJ");
      return;
    case 0x0133:
      out->append(u"ij");
      return;
    case 0x017F:
      out->push_back(u's');
      return;
    case 0x2070:
    case 0x2080:
      out->push_back(u'0');
      return;
    case 0x2116:
      out->append(u"No");
      return;
    case 0x2122:
      out->append(u"TM");
      return;
    case 0xFB00:
      out->append(u"ff");
      return;
    case 0xFB01:
      out->append(u"fi");
      return;
    case 0xFB02:
      out->append(u"fl");
      return;
    case 0xFB03:
      out->append(u"ffi");
      return;
    case 0xFB04:
      out->append(u"ffl");
      return;
    case 0xFB05:
    case 0xFB06:
      out->append(u"st");
      return;
    case 0xFFE0:
      out->push_back(0x00A2);
      return;
    case 0xFFE1:
      out->push_back(0x00A3);
      return;
    case 0xFFE2:
      out->push_back(0x00AC);
      return;
    case 0xFFE4:
      out->push_back(0x00A6);
      return;
    case 0xFFE5:
      out->push_back(0x00A5);
      return;
    case 0xFFE6:
      out->push_back(0x20A9);
      return;
    default:
      if (cp >= 0x2000 && cp <= 0x200A) {
        out->push_back(u' ');
        return;
      }
      if (cp >= 0x2074 && cp <= 0x2079) {
        out->push_back(static_cast<char16_t>(u'4' + (cp - 0x2074)));
        return;
      }
      if (cp >= 0x2084 && cp <= 0x2089) {
        out->push_back(static_cast<char16_t>(u'4' + (cp - 0x2084)));
        return;
      }
      if (cp >= 0x2460 && cp <= 0x2468) {
        out->push_back(static_cast<char16_t>(u'1' + (cp - 0x2460)));
        return;
      }
      if (cp >= 0x24B6 && cp <= 0x24CF) {
        out->push_back(static_cast<char16_t>(u'A' + (cp - 0x24B6)));
        return;
      }
      if (cp >= 0x24D0 && cp <= 0x24E9) {
        out->push_back(static_cast<char16_t>(u'a' + (cp - 0x24D0)));
        return;
      }
      AppendCodePoint(out, cp);
      return;
  }
}

std::u16string NormalizePiece(UChar32 cp,
                              bool nfd_only,
                              const icu::Normalizer2* nfd,
                              const icu::Normalizer2* nfkd) {
  std::u16string base;
  if (!nfd_only && nfkd) {
    icu::UnicodeString src(cp);
    UErrorCode st = U_ZERO_ERROR;
    icu::UnicodeString out = nfkd->normalize(src, st);
    if (U_SUCCESS(st)) {
      base.assign(out.getBuffer(), out.getBuffer() + out.length());
      return base;
    }
  }
  if (!nfd_only) {
    AppendCompatFallback(cp, &base);
  } else {
    AppendCodePoint(&base, cp);
  }
  if (nfd) {
    icu::UnicodeString src(base.data(), static_cast<int32_t>(base.size()));
    UErrorCode st = U_ZERO_ERROR;
    icu::UnicodeString out = nfd->normalize(src, st);
    if (U_SUCCESS(st)) {
      base.assign(out.getBuffer(), out.getBuffer() + out.length());
    }
  }
  return base;
}

FoldedTextData FoldTextIcu(std::u16string_view original,
                           const SearchOptions& options) {
  FoldedTextData result;
  result.original = original;
  result.folded.reserve(original.size());
  result.map.reserve(original.size());

  UErrorCode nfd_err = U_ZERO_ERROR;
  const icu::Normalizer2* nfd = icu::Normalizer2::getNFDInstance(nfd_err);
  if (U_FAILURE(nfd_err)) {
    nfd = nullptr;
  }
  UErrorCode nfkd_err = U_ZERO_ERROR;
  const icu::Normalizer2* nfkd = icu::Normalizer2::getNFKDInstance(nfkd_err);
  if (U_FAILURE(nfkd_err)) {
    nfkd = nullptr;
  }

  const bool keep_case = options.match_case;
  const bool keep_marks = options.match_diacritics;
  const bool drop_whitespace = options.ignore_whitespace;
  const bool keep_width = options.match_width;
  const icu::Locale& root = icu::Locale::getRoot();

  bool last_was_space = false;
  uint32_t index = 0;
  const uint32_t total = static_cast<uint32_t>(original.size());
  while (index < total) {
    const uint32_t origin_index = index;
    UChar32 cp = 0;
    U16_NEXT(original.data(), index, total, cp);

    if (IsIgnorable(cp)) {
      continue;
    }

    std::u16string piece;
    if (keep_width && cp == 0x3000) {
      if (!drop_whitespace) {
        piece.push_back(0x3000);
      }
    } else if (IsJsWhitespace(cp)) {
      piece.push_back(u' ');
    } else {
      piece = NormalizePiece(cp, keep_width && IsWidthForm(cp), nfd, nfkd);
      if (!keep_marks) {
        std::u16string stripped;
        stripped.reserve(piece.size());
        uint32_t p = 0;
        while (p < piece.size()) {
          UChar32 sub_cp = 0;
          U16_NEXT(piece.data(), p, piece.size(), sub_cp);
          if (!IsCombiningMark(sub_cp)) {
            AppendCodePoint(&stripped, sub_cp);
          }
        }
        piece.swap(stripped);
      }
      if (!keep_case && !piece.empty()) {
        icu::UnicodeString u(piece.data(), static_cast<int32_t>(piece.size()));
        u.toUpper(root);
        u.toLower(root);
        piece.assign(u.getBuffer(), u.getBuffer() + u.length());
      }
    }

    for (size_t u = 0; u < piece.size(); ++u) {
      const char16_t unit = piece[u];
      if (IsJsWhitespace(unit) && !(keep_width && unit == 0x3000)) {
        if (drop_whitespace || last_was_space) {
          continue;
        }
        result.folded.push_back(u' ');
        result.map.push_back(origin_index);
        last_was_space = true;
      } else {
        result.folded.push_back(unit);
        result.map.push_back(origin_index);
        last_was_space = false;
      }
    }
  }
  return result;
}

std::pair<uint32_t, uint32_t> ToOriginalRange(const FoldedTextData& folded,
                                              uint32_t folded_start,
                                              uint32_t folded_len) {
  const uint32_t start = folded.map[folded_start];
  const uint32_t last_orig = folded.map[folded_start + folded_len - 1];
  const uint32_t end = last_orig + CodePointUnitsAt(folded.original, last_orig);
  return {start, end - start};
}

bool IsWholeWordHit(const FoldedTextData& haystack,
                    uint32_t at,
                    uint32_t needle_len,
                    bool ignore_whitespace) {
  if (!ignore_whitespace) {
    return !WordBefore(haystack.folded, at) &&
           !WordAt(haystack.folded, at + needle_len);
  }
  auto [start, count] = ToOriginalRange(haystack, at, needle_len);
  return !WordBefore(haystack.original, start) &&
         !WordAt(haystack.original, start + count);
}

bool IsWhitespaceOnly(std::u16string_view s) {
  uint32_t i = 0;
  while (i < s.size()) {
    UChar32 cp = 0;
    U16_NEXT(s.data(), i, s.size(), cp);
    if (!IsJsWhitespace(cp)) {
      return false;
    }
  }
  return true;
}

ByteString U16ViewToUtf8(std::u16string_view slice, bool flatten_whitespace) {
  std::string out;
  out.reserve(slice.size() * 2);
  uint32_t i = 0;
  while (i < slice.size()) {
    UChar32 cp = 0;
    U16_NEXT(slice.data(), i, slice.size(), cp);
    if (flatten_whitespace && IsJsWhitespace(cp)) {
      out.push_back(' ');
      continue;
    }
    if (cp <= 0x7F) {
      out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FF) {
      out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
      out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
      out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
  }
  return ByteString(out.data(), out.size());
}

SearchSnippetResult BuildSnippetIcu(std::u16string_view text,
                                    uint32_t range_start,
                                    uint32_t range_count) {
  const uint32_t match_end = range_start + range_count;
  uint32_t start =
      range_start > kSnippetContextUnits ? range_start - kSnippetContextUnits : 0;
  if (start > 0) {
    for (uint32_t i = start; i < range_start; ++i) {
      if (IsJsWhitespace(text[i])) {
        start = i + 1;
        break;
      }
    }
    if (start < range_start && U16_IS_TRAIL(text[start])) {
      ++start;
    }
  }

  uint32_t end =
      std::min<uint32_t>(static_cast<uint32_t>(text.size()),
                         match_end + kSnippetContextUnits);
  if (end < text.size()) {
    for (uint32_t i = end; i > match_end; --i) {
      if (IsJsWhitespace(text[i - 1])) {
        end = i - 1;
        break;
      }
    }
    if (end > match_end && U16_IS_TRAIL(text[end])) {
      --end;
    }
  }

  return SearchSnippetResult{
      U16ViewToUtf8(text.substr(start, range_start - start), true),
      U16ViewToUtf8(text.substr(range_start, range_count), true),
      U16ViewToUtf8(text.substr(match_end, end - match_end), true),
  };
}

}  // namespace

SearchExecutionResult ExecuteIcuPageSearch(std::u16string_view page_text,
                                           const SearchOptions& options) {
  SearchExecutionResult result;
  if (!options.is_regex) {
    const FoldedTextData needle_data = FoldTextIcu(options.pattern, options);
    if (needle_data.folded.empty() || IsWhitespaceOnly(needle_data.folded)) {
      return result;
    }
    const FoldedTextData haystack = FoldTextIcu(page_text, options);
    if (haystack.folded.size() < needle_data.folded.size()) {
      return result;
    }

    const uint32_t needle_len = static_cast<uint32_t>(needle_data.folded.size());
    size_t from = 0;
    while (from + needle_len <= haystack.folded.size()) {
      const size_t found = haystack.folded.find(needle_data.folded, from);
      if (found == std::u16string::npos) {
        break;
      }
      const uint32_t at = static_cast<uint32_t>(found);
      if (options.whole_word &&
          !IsWholeWordHit(haystack, at, needle_len, options.ignore_whitespace)) {
        from = at + 1;
        continue;
      }
      if (options.match_diacritics &&
          at + needle_len < haystack.folded.size()) {
        uint32_t pos = at + needle_len;
        UChar32 after = 0;
        U16_NEXT(haystack.folded.data(), pos, haystack.folded.size(), after);
        if (IsCombiningMark(after)) {
          from = at + 1;
          continue;
        }
      }
      auto [orig_start, orig_count] = ToOriginalRange(haystack, at, needle_len);
      SearchMatchResult match;
      match.text_start = orig_start;
      match.text_count = orig_count;
      if (options.include_snippets) {
        match.snippet = BuildSnippetIcu(page_text, orig_start, orig_count);
      }
      result.matches.push_back(std::move(match));
      from = at + needle_len;
    }
    return result;
  }

  // Regex path
  icu::UnicodeString icu_pattern(
      options.pattern.data(), static_cast<int32_t>(options.pattern.size()));
  uint32_t flags = UREGEX_MULTILINE;
  if (!options.match_case) {
    flags |= UREGEX_CASE_INSENSITIVE;
  }
  UParseError parse_err = {};
  UErrorCode status = U_ZERO_ERROR;
  std::unique_ptr<icu::RegexPattern> pattern(
      icu::RegexPattern::compile(icu_pattern, flags, parse_err, status));
  if (U_FAILURE(status) || !pattern) {
    result.ok = false;
    result.error_issue = "syntax";
    result.error_message = "ICU regex compilation failed";
    return result;
  }

  icu::UnicodeString haystack(
      page_text.data(), static_cast<int32_t>(page_text.size()));
  status = U_ZERO_ERROR;
  std::unique_ptr<icu::RegexMatcher> matcher(pattern->matcher(haystack, status));
  if (U_FAILURE(status) || !matcher) {
    result.ok = false;
    result.error_issue = "syntax";
    result.error_message = "ICU regex matcher initialization failed";
    return result;
  }

  matcher->setTimeLimit(kRegexTimeLimitUnits, status);
  status = U_ZERO_ERROR;

  int32_t pos = 0;
  const int32_t total = static_cast<int32_t>(page_text.size());
  while (pos <= total) {
    status = U_ZERO_ERROR;
    if (!matcher->find(pos, status) || U_FAILURE(status)) {
      break;
    }
    const int32_t match_start = matcher->start(status);
    const int32_t match_end = matcher->end(status);
    if (U_FAILURE(status)) {
      break;
    }
    if (match_end == match_start) {
      if (match_end >= total) {
        break;
      }
      pos = match_end +
            static_cast<int32_t>(
                CodePointUnitsAt(page_text, static_cast<uint32_t>(match_end)));
      continue;
    }
    pos = match_end;

    const uint32_t start = static_cast<uint32_t>(match_start);
    const uint32_t count = static_cast<uint32_t>(match_end - match_start);
    if (options.whole_word &&
        (WordBefore(page_text, start) || WordAt(page_text, start + count))) {
      continue;
    }

    SearchMatchResult match;
    match.text_start = start;
    match.text_count = count;
    if (options.include_snippets) {
      match.snippet = BuildSnippetIcu(page_text, start, count);
    }
    result.matches.push_back(std::move(match));
  }
  return result;
}

}  // namespace epdf_baidu
