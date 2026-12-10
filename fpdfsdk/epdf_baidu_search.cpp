// Copyright 2026 Baidu Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "public/epdf_baidu_search.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "core/fpdftext/cpdf_textpage.h"
#include "core/fxcrt/epdf_baidu_icu_search.h"
#include "core/fxcrt/fx_string.h"
#include "core/fxcrt/numerics/safe_conversions.h"
#include "core/fxcrt/span.h"
#include "core/fxcrt/utf16.h"
#include "core/fxcrt/widestring.h"
#include "fpdfsdk/cpdfsdk_helpers.h"
#include "fpdfsdk/epdf_baidu_json.h"

namespace {

void* AllocJsonResult(const std::string& json, unsigned long* out_size) {
  if (out_size) {
    *out_size = static_cast<unsigned long>(json.size());
  }
  void* buf = std::malloc(json.empty() ? 1 : json.size());
  if (!buf) {
    if (out_size) {
      *out_size = 0;
    }
    return nullptr;
  }
  if (!json.empty()) {
    std::memcpy(buf, json.data(), json.size());
  }
  return buf;
}

float EffectiveCharFontSize(const CPDF_TextPage* textpage,
                            int index,
                            const FS_MATRIX& matrix) {
  const float raw = textpage->GetCharFontSize(static_cast<size_t>(index));
  const float y_scale = std::hypot(matrix.c, matrix.d);
  if (std::isfinite(y_scale) && y_scale > 0.0f) {
    return raw * y_scale;
  }
  return raw;
}

bool IsNoncharacterCodePoint(uint32_t cp) {
  return (cp >= 0xFDD0 && cp <= 0xFDEF) || (cp & 0xFFFEu) == 0xFFFEu;
}

struct CharMapAnchor {
  uint32_t char_index = 0;
  uint32_t text_offset = 0;
};

struct PageTextProjection {
  uint32_t char_count = 0;
  std::u16string text;
  std::vector<CharMapAnchor> anchors;
};

PageTextProjection ExtractNormalizedPageText(const CPDF_TextPage* textpage) {
  PageTextProjection out;
  const int raw_count = textpage ? textpage->CountChars() : 0;
  if (raw_count <= 0) {
    return out;
  }
  out.char_count = static_cast<uint32_t>(raw_count);
  const WideString raw_wide = textpage->GetPageText(0, raw_count);
  const ByteString utf16le = raw_wide.ToUTF16LE();
  const auto units_span =
      fxcrt::reinterpret_span<const char16_t>(utf16le.span());

  // Strip the trailing UTF-16 NUL terminator added by WideString::ToUTF16LE().
  const size_t raw_len =
      units_span.empty() ? 0 : units_span.size() - 1;
  out.text.reserve(raw_len);

  size_t raw_pos = 0;
  for (uint32_t c = 0; c < out.char_count; ++c) {
    size_t units = 1;
    if (textpage->TextIndexFromCharIndex(static_cast<int>(c)) < 0) {
      units = 0;
    } else if (pdfium::IsSupplementary(static_cast<uint32_t>(
                   textpage->GetCharInfo(c).unicode()))) {
      units = 2;
    }

    size_t slice_end = std::min(raw_pos + units, raw_len);
    size_t slice_len = slice_end > raw_pos ? slice_end - raw_pos : 0;
    std::u16string piece;
    if (slice_len == 1) {
      const char16_t ch = units_span[raw_pos];
      if (ch == u'\r') {
        const bool next_is_lf = slice_end < raw_len && units_span[slice_end] == u'\n';
        if (!next_is_lf) {
          piece.push_back(u'\n');
        }
      } else if (!IsNoncharacterCodePoint(ch)) {
        piece.push_back(ch);
      }
    } else if (slice_len == 2) {
      const char16_t lead = units_span[raw_pos];
      const char16_t trail = units_span[raw_pos + 1];
      uint32_t cp = lead;
      if (lead >= 0xD800 && lead <= 0xDBFF && trail >= 0xDC00 &&
          trail <= 0xDFFF) {
        cp = 0x10000u +
             ((static_cast<uint32_t>(lead - 0xD800) << 10) |
              static_cast<uint32_t>(trail - 0xDC00));
      }
      if (!IsNoncharacterCodePoint(cp)) {
        piece.push_back(lead);
        piece.push_back(trail);
      }
    }

    out.text.append(piece);
    if (piece.size() != 1) {
      out.anchors.push_back(
          CharMapAnchor{c + 1, static_cast<uint32_t>(out.text.size())});
    }
    raw_pos = slice_end;
  }
  return out;
}

uint32_t BoundaryTextOffset(const PageTextProjection& proj, uint32_t boundary) {
  const uint32_t b = std::min(boundary, proj.char_count);
  if (proj.anchors.empty()) {
    return std::min<uint32_t>(b, static_cast<uint32_t>(proj.text.size()));
  }
  size_t lo = 0;
  size_t hi = proj.anchors.size();
  const CharMapAnchor* best = nullptr;
  while (lo < hi) {
    const size_t mid = lo + (hi - lo) / 2;
    if (proj.anchors[mid].char_index <= b) {
      best = &proj.anchors[mid];
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  if (!best) {
    return b;
  }
  return best->text_offset + (b - best->char_index);
}

uint32_t CharBoundaryAtTextOffset(const PageTextProjection& proj,
                                  uint32_t target,
                                  bool bias_start) {
  const uint32_t clamped =
      std::min<uint32_t>(target, static_cast<uint32_t>(proj.text.size()));
  uint32_t lo = 0;
  uint32_t hi = proj.char_count;
  if (bias_start) {
    while (lo < hi) {
      const uint32_t mid = lo + (hi - lo + 1) / 2;
      if (BoundaryTextOffset(proj, mid) <= clamped) {
        lo = mid;
      } else {
        hi = mid - 1;
      }
    }
    return lo;
  }
  while (lo < hi) {
    const uint32_t mid = lo + (hi - lo) / 2;
    if (BoundaryTextOffset(proj, mid) >= clamped) {
      hi = mid;
    } else {
      lo = mid + 1;
    }
  }
  return lo;
}

std::pair<uint32_t, uint32_t> CharRangeForTextOffsets(
    const PageTextProjection& proj,
    uint32_t start_offset,
    uint32_t count) {
  const uint32_t end_offset = start_offset + count;
  if (end_offset <= start_offset) {
    return {CharBoundaryAtTextOffset(proj, start_offset, false), 0};
  }
  const uint32_t start = CharBoundaryAtTextOffset(proj, start_offset, true);
  const uint32_t end = CharBoundaryAtTextOffset(proj, end_offset, false);
  return {start, end > start ? end - start : 0};
}

std::u16string WideToU16String(const WideString& ws) {
  const ByteString u16le = ws.ToUTF16LE();
  const auto span = fxcrt::reinterpret_span<const char16_t>(u16le.span());
  if (span.size() <= 1) {
    return std::u16string();
  }
  return std::u16string(span.data(), span.size() - 1);
}

}  // namespace

FPDF_EXPORT int FPDF_CALLCONV
EPDFBaidu_TextGetPageGeometry(FPDF_TEXTPAGE text_page,
                              int start_index,
                              int count,
                              EPDF_PAGE_CHAR_GEOMETRY* buffer) {
  CPDF_TextPage* textpage = CPDFTextPageFromFPDFTextPage(text_page);
  if (!textpage) {
    return -1;
  }
  const int char_count = textpage->CountChars();
  if (!buffer || count <= 0 || start_index < 0 || start_index >= char_count) {
    return 0;
  }
  const int written = std::min(count, char_count - start_index);
  pdfium::span<EPDF_PAGE_CHAR_GEOMETRY> out =
      UNSAFE_BUFFERS(pdfium::span(buffer, static_cast<size_t>(written)));

  auto geo_at = [&](int idx) {
    EPDF_CHAR_GEOMETRY g = {};
    EPDFText_GetCharGeometry(text_page, idx, &g);
    return g;
  };

  FPDF_PAGEOBJECT run_object = FPDFText_GetTextObject(text_page, 0);
  uint32_t run = 0;
  float prev_font_size = EffectiveCharFontSize(textpage, 0, geo_at(0).matrix);
  for (int i = 1; i <= start_index; ++i) {
    FPDF_PAGEOBJECT object = FPDFText_GetTextObject(text_page, i);
    const float eff_size = EffectiveCharFontSize(textpage, i, geo_at(i).matrix);
    if (object != run_object || std::abs(eff_size - prev_font_size) > 1e-4f) {
      ++run;
      run_object = object;
      prev_font_size = eff_size;
    }
  }

  float font_size = prev_font_size;
  for (int i = 0; i < written; ++i) {
    const int index = start_index + i;
    EPDF_CHAR_GEOMETRY geo = geo_at(index);
    FPDF_PAGEOBJECT object = FPDFText_GetTextObject(text_page, index);
    const float eff_size = EffectiveCharFontSize(textpage, index, geo.matrix);
    if (i > 0 &&
        (object != run_object || std::abs(eff_size - font_size) > 1e-4f)) {
      ++run;
      run_object = object;
      font_size = eff_size;
    } else if (i == 0) {
      font_size = eff_size;
    }
    out[static_cast<size_t>(i)] = {geo, run, eff_size};
  }
  return written;
}

FPDF_EXPORT void* FPDF_CALLCONV
EPDFBaidu_SearchPageToOwnedBuffer(FPDF_TEXTPAGE text_page,
                                  FPDF_BYTESTRING query_json,
                                  unsigned long* out_size) {
  if (out_size) {
    *out_size = 0;
  }
  CPDF_TextPage* textpage = CPDFTextPageFromFPDFTextPage(text_page);
  if (!textpage || !query_json) {
    return AllocJsonResult(
        "{\"ok\":false,\"issue\":\"syntax\",\"message\":\"invalid search arguments\"}",
        out_size);
  }
  auto parsed = epdf_baidu::JsonReader::Parse(query_json);
  if (!parsed || parsed->type != epdf_baidu::JsonValue::Type::kObject) {
    return AllocJsonResult(
        "{\"ok\":false,\"issue\":\"syntax\",\"message\":\"invalid query JSON\"}",
        out_size);
  }

  epdf_baidu::SearchOptions opts;
  if (auto text = parsed->GetWide("text")) {
    opts.pattern = WideToU16String(*text);
  }
  opts.is_regex = parsed->GetBool("regex").value_or(false);
  opts.match_case = parsed->GetBool("matchCase").value_or(false);
  opts.match_diacritics = parsed->GetBool("matchDiacritics").value_or(false);
  opts.ignore_whitespace = parsed->GetBool("ignoreWhitespace").value_or(false);
  opts.match_width = parsed->GetBool("matchWidth").value_or(false);
  opts.whole_word = parsed->GetBool("wholeWord").value_or(false);
  opts.include_snippets = parsed->GetBool("snippets").value_or(false);

  const PageTextProjection proj = ExtractNormalizedPageText(textpage);
  const epdf_baidu::SearchExecutionResult res =
      epdf_baidu::ExecuteIcuPageSearch(proj.text, opts);
  if (!res.ok) {
    std::ostringstream os;
    os << "{\"ok\":false,\"issue\":";
    epdf_baidu::AppendJsonString(os, res.error_issue.AsStringView());
    os << ",\"message\":";
    epdf_baidu::AppendJsonString(os, res.error_message.AsStringView());
    os << "}";
    return AllocJsonResult(os.str(), out_size);
  }

  std::ostringstream os;
  os << "{\"ok\":true,\"matches\":[";
  for (size_t i = 0; i < res.matches.size(); ++i) {
    if (i > 0) {
      os << ',';
    }
    const auto& m = res.matches[i];
    auto [char_start, char_count] =
        CharRangeForTextOffsets(proj, m.text_start, m.text_count);
    os << "{\"start\":" << char_start << ",\"count\":" << char_count
       << ",\"textStart\":" << m.text_start << ",\"textCount\":" << m.text_count;
    if (opts.include_snippets) {
      os << ",\"snippet\":{\"before\":";
      epdf_baidu::AppendJsonString(os, m.snippet.before_utf8.AsStringView());
      os << ",\"match\":";
      epdf_baidu::AppendJsonString(os, m.snippet.match_utf8.AsStringView());
      os << ",\"after\":";
      epdf_baidu::AppendJsonString(os, m.snippet.after_utf8.AsStringView());
      os << "}";
    }
    os << "}";
  }
  os << "]}";
  return AllocJsonResult(os.str(), out_size);
}
