// Copyright 2026 Baidu Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "public/epdf_baidu_decorations.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <iomanip>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "constants/page_object.h"
#include "core/fpdfapi/font/cpdf_font.h"
#include "core/fpdfapi/page/cpdf_image.h"
#include "core/fpdfapi/page/cpdf_page.h"
#include "core/fpdfapi/parser/cpdf_array.h"
#include "core/fpdfapi/parser/cpdf_base_document.h"
#include "core/fpdfapi/parser/cpdf_dictionary.h"
#include "core/fpdfapi/parser/cpdf_document.h"
#include "core/fpdfapi/parser/cpdf_document_view_scope.h"
#include "core/fpdfapi/parser/cpdf_layer_document.h"
#include "core/fpdfapi/parser/cpdf_name.h"
#include "core/fpdfapi/parser/cpdf_number.h"
#include "core/fpdfapi/parser/cpdf_parser.h"
#include "core/fpdfapi/parser/cpdf_reference.h"
#include "core/fpdfapi/parser/cpdf_stream.h"
#include "core/fpdfapi/parser/cpdf_stream_acc.h"
#include "core/fpdfapi/parser/cpdf_string.h"
#include "core/fpdfapi/parser/fpdf_parser_decode.h"
#include "core/fpdfdoc/cpdf_annot.h"
#include "core/fpdfdoc/cpdf_annotfontmap.h"
#include "core/fpdfdoc/cpdf_appearancegenerator.h"
#include "core/fpdfdoc/cpdf_appearancegenerator_internal.h"
#include "core/fpdfdoc/cpdf_richtext.h"
#include "core/fpdfdoc/cpdf_richtextlayout.h"
#include "core/fxcrt/bytestring.h"
#include "core/fxcrt/cfx_read_only_container_stream.h"
#include "core/fxcrt/compiler_specific.h"
#include "core/fxcrt/data_vector.h"
#include "core/fxcrt/fx_coordinates.h"
#include "core/fxcrt/retain_ptr.h"
#include "core/fxcrt/span.h"
#include "core/fxcrt/widestring.h"
#include "fpdfsdk/cpdfsdk_helpers.h"
#include "fpdfsdk/epdf_baidu_file_stream.h"
#include "fpdfsdk/epdf_baidu_image_stream.h"
#include "fpdfsdk/epdf_baidu_json.h"
#include "fpdfsdk/epdf_owned_buffer.h"

namespace {

using epdf_baidu::AppendJsonString;
using epdf_baidu::JsonReader;
using epdf_baidu::JsonValue;

constexpr char kBaiduPieceInfoKey[] = "EPDFBaiduDecoration";
constexpr char kAdbePieceInfoKey[] = "ADBE_CompoundType";
constexpr double kPi = 3.14159265358979323846;

RetainPtr<const CPDF_Object> FindResidentIndirectObject(
    const CPDF_Document* pdf_doc,
    uint32_t objnum) {
  if (!pdf_doc || !objnum) {
    return nullptr;
  }
  if (const CPDF_LayerDocument* layer =
          CPDF_LayerDocument::FromDocument(pdf_doc)) {
    if (RetainPtr<CPDF_Object> local = layer->FindLayerVersion(objnum)) {
      return local;
    }
    const CPDF_BaseDocument* base = layer->GetBaseDocument();
    return base ? base->GetIndirectObject(objnum) : nullptr;
  }
  return pdf_doc->GetIndirectObject(objnum);
}

RetainPtr<const CPDF_Dictionary> ResolveDecorationFormXObjectDict(
    CPDF_Document* pdf_doc,
    const CPDF_Dictionary* xobj_dict,
    ByteStringView key) {
  if (!pdf_doc || !xobj_dict) {
    return nullptr;
  }
  RetainPtr<const CPDF_Object> raw = xobj_dict->GetObjectFor(key);
  if (!raw) {
    return nullptr;
  }
  const CPDF_Reference* ref = raw->AsReference();
  if (!ref) {
    return raw->GetDict();
  }
  const uint32_t objnum = ref->GetRefObjNum();
  if (RetainPtr<const CPDF_Object> resident =
          FindResidentIndirectObject(pdf_doc, objnum)) {
    return resident->GetDict();
  }
  if (CPDF_Parser* parser = pdf_doc->GetParser()) {
    RetainPtr<const CPDF_Dictionary> peeked;
    switch (parser->PeekIndirectObjectHeaderDict(objnum, &peeked)) {
      case CPDF_Parser::HeaderPeekStatus::kNotFound:
        return nullptr;
      case CPDF_Parser::HeaderPeekStatus::kDictionary:
        if (!peeked || peeked->GetNameFor("Subtype") != "Form" ||
            !peeked->KeyExist("PieceInfo")) {
          return nullptr;
        }
        break;
      case CPDF_Parser::HeaderPeekStatus::kCompressedOrNonDict:
        break;
    }
  }
  return xobj_dict->GetDictFor(key);
}

void WriteNum(std::ostringstream& os, float v) {
  if (std::fabs(v) < 1e-4f) {
    v = 0.0f;
  }
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%.4f", v);
  std::string s(buf);
  if (s.find('.') != std::string::npos) {
    while (!s.empty() && s.back() == '0') {
      s.pop_back();
    }
    if (!s.empty() && s.back() == '.') {
      s.pop_back();
    }
  }
  if (s == "-0" || s.empty()) {
    s = "0";
  }
  os << s;
}

std::string MakeBoxCacheKey(const CFX_FloatRect& rect) {
  std::ostringstream oss;
  WriteNum(oss, rect.left);
  oss << ':';
  WriteNum(oss, rect.bottom);
  oss << ':';
  WriteNum(oss, rect.right);
  oss << ':';
  WriteNum(oss, rect.top);
  return oss.str();
}

std::string NormalizeKind(const ByteString& kind) {
  ByteString k = kind;
  k.MakeLower();
  if (k == "watermark") {
    return "watermark";
  }
  if (k == "header-footer" || k == "headerfooter" || k == "header" ||
      k == "footer") {
    return "header-footer";
  }
  if (k == "page-number" || k == "pagenumber") {
    return "page-number";
  }
  if (k == "background") {
    return "background";
  }
  return "";
}

std::string SubtypeToKind(const ByteString& subtype) {
  if (subtype == "Watermark") {
    return "watermark";
  }
  if (subtype == "Header" || subtype == "Footer" || subtype == "HeaderFooter" ||
      subtype == "Pagination") {
    return "header-footer";
  }
  if (subtype == "Background") {
    return "background";
  }
  return "";
}

bool MatchesFilter(const std::string& kind, const ByteString& filter) {
  if (filter.IsEmpty() || filter == "*") {
    return true;
  }
  std::string norm = NormalizeKind(filter);
  return !norm.empty() && kind == norm;
}

bool ParseHexRgb(const ByteString& hex, float* r, float* g, float* b) {
  if (hex.GetLength() != 7 || hex[0] != '#') {
    return false;
  }
  uint32_t rgb = 0;
  for (size_t i = 1; i < 7; ++i) {
    const char ch = hex[i];
    rgb <<= 4;
    if (ch >= '0' && ch <= '9') {
      rgb |= static_cast<uint32_t>(ch - '0');
    } else if (ch >= 'a' && ch <= 'f') {
      rgb |= static_cast<uint32_t>(ch - 'a' + 10);
    } else if (ch >= 'A' && ch <= 'F') {
      rgb |= static_cast<uint32_t>(ch - 'A' + 10);
    } else {
      return false;
    }
  }
  *r = static_cast<float>((rgb >> 16) & 0xFF) / 255.0f;
  *g = static_cast<float>((rgb >> 8) & 0xFF) / 255.0f;
  *b = static_cast<float>(rgb & 0xFF) / 255.0f;
  return true;
}

FX_ARGB ParseHexArgb(const ByteString& hex, FX_ARGB fallback) {
  float r = 0, g = 0, b = 0;
  if (!ParseHexRgb(hex, &r, &g, &b)) {
    return fallback;
  }
  return ArgbEncode(255, static_cast<int>(std::lround(r * 255.0f)),
                    static_cast<int>(std::lround(g * 255.0f)),
                    static_cast<int>(std::lround(b * 255.0f)));
}

CFX_FloatRect GetInheritedPageBox(const CPDF_Dictionary* page_dict,
                                  const char* key) {
  const CPDF_Dictionary* cur = page_dict;
  for (int depth = 0; depth < 32 && cur; ++depth) {
    RetainPtr<const CPDF_Array> arr = cur->GetArrayFor(key);
    if (arr && arr->size() == 4) {
      CFX_FloatRect r = arr->GetRect();
      r.Normalize();
      return r;
    }
    RetainPtr<const CPDF_Dictionary> parent = cur->GetDictFor("Parent");
    cur = parent.Get();
  }
  return CFX_FloatRect();
}

CFX_FloatRect ResolvePageCropBox(const CPDF_Dictionary* page_dict) {
  CFX_FloatRect crop = GetInheritedPageBox(page_dict, "CropBox");
  if (crop.Width() > 0.1f && crop.Height() > 0.1f) {
    return crop;
  }
  CFX_FloatRect media = GetInheritedPageBox(page_dict, "MediaBox");
  if (media.Width() > 0.1f && media.Height() > 0.1f) {
    return media;
  }
  return CFX_FloatRect(0.0f, 0.0f, 612.0f, 792.0f);
}

RetainPtr<const CPDF_Dictionary> ResolveInheritedPageResources(
    const CPDF_Dictionary* page_dict) {
  const CPDF_Dictionary* cur = page_dict;
  for (int depth = 0; depth < 32 && cur; ++depth) {
    RetainPtr<const CPDF_Dictionary> res =
        cur->GetDictFor(pdfium::page_object::kResources);
    if (res) {
      return res;
    }
    RetainPtr<const CPDF_Dictionary> parent = cur->GetDictFor("Parent");
    cur = parent.Get();
  }
  return nullptr;
}

RetainPtr<CPDF_Dictionary> MaterializeDirectPageResources(
    CPDF_Document* doc,
    CPDF_Dictionary* page_dict) {
  RetainPtr<const CPDF_Dictionary> cur =
      page_dict->GetDictFor(pdfium::page_object::kResources);
  if (!cur) {
    cur = ResolveInheritedPageResources(page_dict);
  }
  RetainPtr<CPDF_Dictionary> own;
  if (cur) {
    RetainPtr<CPDF_Object> cloned = cur->Clone();
    if (cloned && cloned->IsDictionary()) {
      own = pdfium::WrapRetain(cloned->AsMutableDictionary());
    }
  }
  if (!own) {
    own = pdfium::MakeRetain<CPDF_Dictionary>(doc->GetByteStringPool());
  }
  // Materialize XObject and Properties subdicts directly so modifications never
  // mutate indirect shared subdicts across untouched pages.
  for (const char* subkey : {"XObject", "Properties", "ExtGState"}) {
    RetainPtr<const CPDF_Dictionary> sub = own->GetDictFor(subkey);
    if (sub && sub->GetObjNum() != 0) {
      RetainPtr<CPDF_Object> sub_clone = sub->Clone();
      if (sub_clone) {
        own->SetFor(subkey, std::move(sub_clone));
      }
    }
  }
  page_dict->SetFor(pdfium::page_object::kResources, own);
  return own;
}

std::string ReadPageContentsBytes(const CPDF_Dictionary* page_dict) {
  RetainPtr<const CPDF_Object> contents =
      page_dict->GetDirectObjectFor(pdfium::page_object::kContents);
  if (!contents) {
    return "";
  }
  std::string combined;
  auto append_stream = [&](const CPDF_Stream* s) {
    if (!s) {
      return;
    }
    auto acc = pdfium::MakeRetain<CPDF_StreamAcc>(pdfium::WrapRetain(s));
    acc->LoadAllDataFiltered();
    pdfium::span<const uint8_t> sp = acc->GetSpan();
    if (!sp.empty()) {
      if (!combined.empty() && combined.back() != '\n' &&
          combined.back() != ' ') {
        combined.push_back('\n');
      }
      combined.append(reinterpret_cast<const char*>(sp.data()), sp.size());
    }
  };
  if (const CPDF_Stream* single = contents->AsStream()) {
    append_stream(single);
  } else if (const CPDF_Array* arr = contents->AsArray()) {
    for (size_t i = 0; i < arr->size(); ++i) {
      append_stream(arr->GetStreamAt(i).Get());
    }
  }
  return combined;
}

struct ParsedXObjectDecoration {
  std::string kind;
  std::string source;  // "baidu" | "external"
  std::string subtype;
  std::string slot;
  std::string spec_json;
};

std::optional<ParsedXObjectDecoration> InspectFormXObjectDecoration(
    const CPDF_Dictionary* xobj_dict) {
  if (!xobj_dict || xobj_dict->GetNameFor("Subtype") != "Form") {
    return std::nullopt;
  }
  RetainPtr<const CPDF_Dictionary> piece_info =
      xobj_dict->GetDictFor("PieceInfo");
  if (!piece_info) {
    return std::nullopt;
  }

  // 1. Check Baidu private decoration metadata.
  if (RetainPtr<const CPDF_Dictionary> baidu =
          piece_info->GetDictFor(kBaiduPieceInfoKey)) {
    ByteString priv = baidu->GetByteStringFor("Private");
    std::optional<JsonValue> parsed = JsonReader::Parse(priv.AsStringView());
    if (parsed.has_value()) {
      ByteString kind_str = parsed->GetUtf8("kind").value_or(ByteString());
      std::string kind = NormalizeKind(kind_str);
      if (!kind.empty()) {
        ParsedXObjectDecoration out;
        out.kind = kind;
        out.source = "baidu";
        out.subtype = parsed->GetUtf8("subtype").value_or(ByteString()).c_str();
        out.slot = parsed->GetUtf8("slot").value_or(kind_str).c_str();
        out.spec_json = std::string(priv.c_str(), priv.GetLength());
        return out;
      }
    }
  }

  // 2. Check Adobe Acrobat /ADBE_CompoundType or WPS PieceInfo markers.
  if (RetainPtr<const CPDF_Dictionary> adbe =
          piece_info->GetDictFor(kAdbePieceInfoKey)) {
    ByteString priv = adbe->GetNameFor("Private");
    if (priv.IsEmpty()) {
      priv = adbe->GetByteStringFor("Private");
    }
    std::string kind = SubtypeToKind(priv);
    if (!kind.empty()) {
      ParsedXObjectDecoration out;
      out.kind = kind;
      out.source = "external";
      out.subtype = priv.c_str();
      out.slot = "external:" + kind;
      return out;
    }
  }

  // 3. Check common WPS/Kingsoft PieceInfo keys or Background/Watermark hints.
  CPDF_DictionaryLocker locker(piece_info);
  for (const auto& kv : locker) {
    ByteString key_lower = kv.first;
    key_lower.MakeLower();
    if (key_lower.Contains("watermark")) {
      return ParsedXObjectDecoration{"watermark", "external", "Watermark",
                                     "external:watermark", ""};
    }
    if (key_lower.Contains("header") || key_lower.Contains("footer")) {
      return ParsedXObjectDecoration{"header-footer", "external", "HeaderFooter",
                                     "external:header-footer", ""};
    }
    if (key_lower.Contains("background")) {
      return ParsedXObjectDecoration{"background", "external", "Background",
                                     "external:background", ""};
    }
  }
  return std::nullopt;
}

// Minimal PDF content token scanner for identifying top-level /Artifact BDC..EMC
// blocks and /OC BDC wrappers around decorations so removal strips cleanly without
// damaging page content or nested strings/comments.
struct ContentRange {
  size_t start = 0;
  size_t end = 0;
  std::string kind;
  std::string source;
  std::string subtype;
  std::string xobj_name;
};

bool IsPdfWhitespace(char c) {
  return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' ||
         c == '\0';
}

bool IsPdfDelimiter(char c) {
  return IsPdfWhitespace(c) || c == '(' || c == ')' || c == '<' || c == '>' ||
         c == '[' || c == ']' || c == '{' || c == '}' || c == '/' || c == '%';
}

struct PdfToken {
  enum class Type { kWord, kName, kString, kHex, kDict, kArray, kOther };
  Type type = Type::kOther;
  size_t start = 0;
  size_t end = 0;
  std::string text;
};

std::vector<PdfToken> TokenizeContent(const std::string& src) {
  std::vector<PdfToken> tokens;
  size_t i = 0;
  const size_t n = src.size();
  while (i < n) {
    if (IsPdfWhitespace(src[i])) {
      ++i;
      continue;
    }
    if (src[i] == '%') {
      while (i < n && src[i] != '\r' && src[i] != '\n') {
        ++i;
      }
      continue;
    }
    const size_t start = i;
    if (src[i] == '/') {
      ++i;
      while (i < n && !IsPdfDelimiter(src[i])) {
        ++i;
      }
      tokens.push_back({PdfToken::Type::kName, start, i,
                        src.substr(start + 1, i - start - 1)});
      continue;
    }
    if (src[i] == '(') {
      int depth = 1;
      ++i;
      while (i < n && depth > 0) {
        if (src[i] == '\\' && i + 1 < n) {
          i += 2;
        } else if (src[i] == '(') {
          ++depth;
          ++i;
        } else if (src[i] == ')') {
          --depth;
          ++i;
        } else {
          ++i;
        }
      }
      tokens.push_back(
          {PdfToken::Type::kString, start, i, src.substr(start, i - start)});
      continue;
    }
    if (src[i] == '<') {
      if (i + 1 < n && src[i + 1] == '<') {
        int depth = 1;
        i += 2;
        while (i < n && depth > 0) {
          if (src[i] == '(') {
            int pd = 1;
            ++i;
            while (i < n && pd > 0) {
              if (src[i] == '\\' && i + 1 < n) {
                i += 2;
              } else if (src[i] == '(') {
                ++pd;
                ++i;
              } else if (src[i] == ')') {
                --pd;
                ++i;
              } else {
                ++i;
              }
            }
          } else if (i + 1 < n && src[i] == '<' && src[i + 1] == '<') {
            ++depth;
            i += 2;
          } else if (i + 1 < n && src[i] == '>' && src[i + 1] == '>') {
            --depth;
            i += 2;
          } else {
            ++i;
          }
        }
        tokens.push_back(
            {PdfToken::Type::kDict, start, i, src.substr(start, i - start)});
        continue;
      }
      ++i;
      while (i < n && src[i] != '>') {
        ++i;
      }
      if (i < n) {
        ++i;
      }
      tokens.push_back(
          {PdfToken::Type::kHex, start, i, src.substr(start, i - start)});
      continue;
    }
    if (src[i] == '[') {
      int depth = 1;
      ++i;
      while (i < n && depth > 0) {
        if (src[i] == '(') {
          int pd = 1;
          ++i;
          while (i < n && pd > 0) {
            if (src[i] == '\\' && i + 1 < n) {
              i += 2;
            } else if (src[i] == '(') {
              ++pd;
              ++i;
            } else if (src[i] == ')') {
              --pd;
              ++i;
            } else {
              ++i;
            }
          }
        } else if (src[i] == '[') {
          ++depth;
          ++i;
        } else if (src[i] == ']') {
          --depth;
          ++i;
        } else {
          ++i;
        }
      }
      tokens.push_back(
          {PdfToken::Type::kArray, start, i, src.substr(start, i - start)});
      continue;
    }
    while (i < n && !IsPdfDelimiter(src[i])) {
      ++i;
    }
    if (i == start) {
      ++i;
    }
    tokens.push_back(
        {PdfToken::Type::kWord, start, i, src.substr(start, i - start)});
  }
  return tokens;
}

std::string ExtractArtifactSubtypeFromProps(const std::string& dict_text) {
  std::string body = dict_text;
  if (body.size() >= 4 && body.compare(0, 2, "<<") == 0 &&
      body.compare(body.size() - 2, 2, ">>") == 0) {
    body = body.substr(2, body.size() - 4);
  }
  const std::vector<PdfToken> inner = TokenizeContent(body);
  for (size_t i = 0; i + 1 < inner.size(); ++i) {
    if (inner[i].type == PdfToken::Type::kName && inner[i].text == "Subtype" &&
        inner[i + 1].type == PdfToken::Type::kName) {
      return inner[i + 1].text;
    }
  }
  for (size_t i = 0; i + 1 < inner.size(); ++i) {
    if (inner[i].type == PdfToken::Type::kName && inner[i].text == "Type" &&
        inner[i + 1].type == PdfToken::Type::kName &&
        inner[i + 1].text == "Pagination") {
      return "Pagination";
    }
  }
  return "";
}

struct BlockInfo {
  size_t start_tok = 0;
  size_t end_tok = 0;
  std::string tag;
  std::string artifact_subtype;
  std::string first_xobj;
};

void ScanPageDecorationBlocks(
    CPDF_Document* pdf_doc,
    const std::string& content,
    const CPDF_Dictionary* xobj_dict,
    std::vector<ContentRange>* out_ranges,
    std::set<std::string>* out_seen_xobjs) {
  const std::vector<PdfToken> toks = TokenizeContent(content);
  struct StackFrame {
    size_t start_tok = 0;
    std::string tag;
    std::string artifact_subtype;
    std::string first_xobj;
  };
  std::vector<StackFrame> stack;

  for (size_t i = 0; i < toks.size(); ++i) {
    const PdfToken& tok = toks[i];
    if (tok.type == PdfToken::Type::kWord &&
        (tok.text == "BDC" || tok.text == "BMC")) {
      StackFrame frame;
      frame.start_tok = tok.text == "BDC" && i >= 2 ? i - 2 : (i >= 1 ? i - 1 : i);
      if (tok.text == "BDC" && i >= 2 &&
          toks[i - 2].type == PdfToken::Type::kName) {
        frame.tag = toks[i - 2].text;
        if (frame.tag == "Artifact" && toks[i - 1].type == PdfToken::Type::kDict) {
          frame.artifact_subtype = ExtractArtifactSubtypeFromProps(toks[i - 1].text);
        }
      } else if (tok.text == "BMC" && i >= 1 &&
                 toks[i - 1].type == PdfToken::Type::kName) {
        frame.tag = toks[i - 1].text;
      }
      stack.push_back(std::move(frame));
    } else if (tok.type == PdfToken::Type::kWord && tok.text == "Do" &&
               i >= 1 && toks[i - 1].type == PdfToken::Type::kName) {
      const std::string& xname = toks[i - 1].text;
      if (!stack.empty()) {
        if (stack.back().first_xobj.empty()) {
          stack.back().first_xobj = xname;
        }
      } else if (xobj_dict) {
        RetainPtr<const CPDF_Dictionary> form = ResolveDecorationFormXObjectDict(
            pdf_doc, xobj_dict, xname.c_str());
        std::optional<ParsedXObjectDecoration> deco =
            InspectFormXObjectDecoration(form.Get());
        if (deco.has_value()) {
          size_t s = toks[i - 1].start;
          size_t e = tok.end;
          // Expand slightly to consume directly wrapping `q /Name Do Q` if present.
          if (i >= 2 && toks[i - 2].type == PdfToken::Type::kWord &&
              toks[i - 2].text == "q" && i + 1 < toks.size() &&
              toks[i + 1].type == PdfToken::Type::kWord &&
              toks[i + 1].text == "Q") {
            s = toks[i - 2].start;
            e = toks[i + 1].end;
          }
          out_ranges->push_back(
              {s, e, deco->kind, deco->source, deco->subtype, xname});
          out_seen_xobjs->insert(xname);
        }
      }
    } else if (tok.type == PdfToken::Type::kWord && tok.text == "EMC" &&
               !stack.empty()) {
      StackFrame frame = std::move(stack.back());
      stack.pop_back();
      std::string xobj_name = frame.first_xobj;
      std::optional<ParsedXObjectDecoration> xdeco;
      if (xobj_dict && !xobj_name.empty()) {
        RetainPtr<const CPDF_Dictionary> form = ResolveDecorationFormXObjectDict(
            pdf_doc, xobj_dict, xobj_name.c_str());
        xdeco = InspectFormXObjectDecoration(form.Get());
      }
      if (xdeco.has_value()) {
        // If wrapped inside an outer /OC ... BDC ... EMC directly around /Artifact,
        // wait until the outer /OC pops if its start immediately precedes or wraps only this.
        bool keep_for_outer = !stack.empty() && stack.back().tag == "OC" &&
                              stack.back().first_xobj.empty();
        if (keep_for_outer) {
          stack.back().first_xobj = xobj_name;
          stack.back().artifact_subtype = frame.artifact_subtype;
        } else {
          out_ranges->push_back({toks[frame.start_tok].start, tok.end,
                                 xdeco->kind, xdeco->source, xdeco->subtype,
                                 xobj_name});
          out_seen_xobjs->insert(xobj_name);
        }
      } else if (frame.tag == "Artifact" && !frame.artifact_subtype.empty()) {
        std::string kind = SubtypeToKind(frame.artifact_subtype.c_str());
        if (!kind.empty()) {
          out_ranges->push_back({toks[frame.start_tok].start, tok.end, kind,
                                 "external", frame.artifact_subtype,
                                 xobj_name});
        }
      }
    }
  }
}

std::string StripRangesFromContent(const std::string& content,
                                   const std::vector<ContentRange>& ranges) {
  if (ranges.empty()) {
    return content;
  }
  std::vector<ContentRange> sorted = ranges;
  std::sort(sorted.begin(), sorted.end(),
            [](const ContentRange& a, const ContentRange& b) {
              return a.start < b.start;
            });
  std::string out;
  out.reserve(content.size());
  size_t cursor = 0;
  for (const auto& r : sorted) {
    if (r.start < cursor) {
      continue;
    }
    if (r.start > cursor) {
      out.append(content, cursor, r.start - cursor);
    }
    cursor = std::max(cursor, r.end);
    // Eat trailing newline after removed block cleanly.
    while (cursor < content.size() &&
           (content[cursor] == '\r' || content[cursor] == '\n')) {
      ++cursor;
    }
  }
  if (cursor < content.size()) {
    out.append(content, cursor, content.size() - cursor);
  }
  return out;
}

ByteString NextUniqueResourceKey(const CPDF_Dictionary* subdict,
                                 const char* prefix) {
  for (int i = 0; i < 100000; ++i) {
    ByteString cand = ByteString::Format("%s%d", prefix, i);
    if (!subdict || !subdict->KeyExist(cand.AsStringView())) {
      return cand;
    }
  }
  return ByteString::Format("%sFallback", prefix);
}

RetainPtr<CPDF_Stream> WriteNewIndirectStream(CPDF_Document* doc,
                                              const std::string& data,
                                              RetainPtr<CPDF_Dictionary> dict) {
  auto bytes = UNSAFE_BUFFERS(pdfium::span<const uint8_t>(
      reinterpret_cast<const uint8_t*>(data.data()), data.size()));
  RetainPtr<CPDF_Stream> stream = doc->NewIndirect<CPDF_Stream>(bytes);
  if (!stream) {
    return nullptr;
  }
  if (dict) {
    RetainPtr<CPDF_Dictionary> sdict = stream->GetMutableDict();
    CPDF_DictionaryLocker locker(dict);
    for (const auto& kv : locker) {
      sdict->SetFor(kv.first, kv.second->Clone());
    }
  }
  return stream;
}

std::string MakeOcgWrapStart(const ByteString& oc_res_key) {
  if (oc_res_key.IsEmpty()) {
    return "";
  }
  return "/OC /" + std::string(oc_res_key.c_str(), oc_res_key.GetLength()) +
         " BDC\n";
}

std::string MakeOcgWrapEnd(const ByteString& oc_res_key) {
  return oc_res_key.IsEmpty() ? "" : "EMC\n";
}

uint32_t RefOrDirectObjNum(const CPDF_Object* obj) {
  if (!obj) {
    return 0;
  }
  if (const CPDF_Reference* ref = obj->AsReference()) {
    return ref->GetRefObjNum();
  }
  return obj->GetObjNum();
}

ByteString EnsurePageOcgResource(CPDF_Document* doc,
                                 CPDF_Dictionary* res_dict,
                                 uint32_t ocg_obj_num) {
  if (ocg_obj_num == 0) {
    return ByteString();
  }
  RetainPtr<CPDF_Dictionary> props = res_dict->GetOrCreateDictFor("Properties");
  {
    CPDF_DictionaryLocker locker(props);
    for (const auto& kv : locker) {
      if (RefOrDirectObjNum(kv.second.Get()) == ocg_obj_num) {
        return kv.first;
      }
    }
  }
  ByteString key = NextUniqueResourceKey(props.Get(), "OCDeco");
  props->SetNewFor<CPDF_Reference>(key, doc, ocg_obj_num);
  return key;
}

void PruneUnusedXObjects(CPDF_Dictionary* res_dict,
                         const std::string& content,
                         const std::vector<std::string>& removed_candidates) {
  if (removed_candidates.empty() || !res_dict) {
    return;
  }
  RetainPtr<CPDF_Dictionary> xobj = res_dict->GetMutableDictFor("XObject");
  if (!xobj) {
    return;
  }
  std::set<std::string> still_used;
  const std::vector<PdfToken> toks = TokenizeContent(content);
  for (size_t i = 1; i < toks.size(); ++i) {
    if (toks[i].type == PdfToken::Type::kWord && toks[i].text == "Do" &&
        toks[i - 1].type == PdfToken::Type::kName) {
      still_used.insert(toks[i - 1].text);
    }
  }
  for (const std::string& cand : removed_candidates) {
    if (still_used.find(cand) == still_used.end()) {
      xobj->RemoveFor(cand.c_str());
    }
  }
}

RetainPtr<CPDF_Stream> CreateImageXObject(CPDF_Document* doc,
                                          const uint8_t* data,
                                          unsigned long size,
                                          int* out_w,
                                          int* out_h) {
  if (!doc || !data || size < 4) {
    return nullptr;
  }
  auto img = pdfium::MakeRetain<CPDF_Image>(doc);
  const bool is_png = size >= 8 && data[0] == 0x89 && data[1] == 0x50 &&
                      data[2] == 0x4E && data[3] == 0x47;
  const bool is_jpeg = size >= 2 && data[0] == 0xFF && data[1] == 0xD8;
  if (is_png) {
    img->SetPng(data, static_cast<size_t>(size));
  } else if (is_jpeg) {
    auto sp = UNSAFE_BUFFERS(
        pdfium::span<const uint8_t>(data, static_cast<size_t>(size)));
    DataVector<uint8_t> vec(sp.begin(), sp.end());
    auto mem_stream =
        pdfium::MakeRetain<CFX_ReadOnlyDataVectorStream>(std::move(vec));
    img->SetJpegImage(std::move(mem_stream));
  } else {
    return nullptr;
  }
  RetainPtr<const CPDF_Stream> s = img->GetStream();
  if (!s) {
    return nullptr;
  }
  if (s->IsInline()) {
    img->ConvertStreamToIndirectObject();
    s = img->GetStream();
  }
  *out_w = img->GetPixelWidth();
  *out_h = img->GetPixelHeight();
  return pdfium::WrapRetain(const_cast<CPDF_Stream*>(s.Get()));
}

void AttachPieceInfo(CPDF_Document* doc,
                     CPDF_Dictionary* form_dict,
                     const ByteString& adbe_subtype,
                     const ByteString& baidu_json) {
  RetainPtr<CPDF_Dictionary> piece = form_dict->GetOrCreateDictFor("PieceInfo");
  RetainPtr<CPDF_Dictionary> adbe = piece->GetOrCreateDictFor(kAdbePieceInfoKey);
  adbe->SetNewFor<CPDF_String>("LastModified", "D:20261209000000Z");
  adbe->SetNewFor<CPDF_Name>("Private", adbe_subtype);
  if (!baidu_json.IsEmpty()) {
    RetainPtr<CPDF_Dictionary> baidu =
        piece->GetOrCreateDictFor(kBaiduPieceInfoKey);
    baidu->SetNewFor<CPDF_String>("LastModified", "D:20261209000000Z");
    baidu->SetNewFor<CPDF_String>("Private", baidu_json);
  }
}

struct OcgEntryInfo {
  uint32_t obj_num = 0;
  WideString name;
  bool visible = true;
};

std::vector<OcgEntryInfo> CollectOcgEntries(const CPDF_Document* doc) {
  std::vector<OcgEntryInfo> result;
  const CPDF_Dictionary* root = doc ? doc->GetRoot() : nullptr;
  RetainPtr<const CPDF_Dictionary> ocp =
      root ? root->GetDictFor("OCProperties") : nullptr;
  if (!ocp) {
    return result;
  }
  RetainPtr<const CPDF_Array> ocgs = ocp->GetArrayFor("OCGs");
  if (!ocgs) {
    return result;
  }
  RetainPtr<const CPDF_Dictionary> d = ocp->GetDictFor("D");
  ByteString base_state = d ? d->GetNameFor("BaseState") : ByteString("ON");
  const bool default_on = base_state != "OFF";
  std::set<uint32_t> on_set;
  std::set<uint32_t> off_set;
  if (d) {
    if (RetainPtr<const CPDF_Array> on = d->GetArrayFor("ON")) {
      for (size_t i = 0; i < on->size(); ++i) {
        if (uint32_t num = RefOrDirectObjNum(on->GetObjectAt(i).Get())) {
          on_set.insert(num);
        }
      }
    }
    if (RetainPtr<const CPDF_Array> off = d->GetArrayFor("OFF")) {
      for (size_t i = 0; i < off->size(); ++i) {
        if (uint32_t num = RefOrDirectObjNum(off->GetObjectAt(i).Get())) {
          off_set.insert(num);
        }
      }
    }
  }
  std::set<uint32_t> seen;
  for (size_t i = 0; i < ocgs->size(); ++i) {
    RetainPtr<const CPDF_Dictionary> ocg = ocgs->GetDictAt(i);
    if (!ocg) {
      continue;
    }
    const uint32_t obj_num = RefOrDirectObjNum(ocgs->GetObjectAt(i).Get());
    if (obj_num == 0 || !seen.insert(obj_num).second) {
      continue;
    }
    bool visible = default_on;
    if (off_set.count(obj_num)) {
      visible = false;
    } else if (on_set.count(obj_num)) {
      visible = true;
    }
    result.push_back({obj_num, ocg->GetUnicodeTextFor("Name"), visible});
  }
  return result;
}

void RemoveRefFromArray(CPDF_Array* arr, uint32_t target_obj_num) {
  if (!arr) {
    return;
  }
  for (size_t i = arr->size(); i > 0; --i) {
    if (RefOrDirectObjNum(arr->GetObjectAt(i - 1).Get()) == target_obj_num) {
      arr->RemoveAt(i - 1);
    }
  }
}

bool ArrayContainsRef(const CPDF_Array* arr, uint32_t target_obj_num) {
  if (!arr) {
    return false;
  }
  for (size_t i = 0; i < arr->size(); ++i) {
    if (RefOrDirectObjNum(arr->GetObjectAt(i).Get()) == target_obj_num) {
      return true;
    }
  }
  return false;
}

struct DrawnTextResult {
  std::string ops;
  float width = 0.0f;
  float height = 0.0f;
};

DrawnTextResult BuildRichTextAtBox(CPDF_AnnotFontMap* font_map,
                                   const WideString& text,
                                   const WideString& family,
                                   int weight,
                                   float font_size,
                                   FX_ARGB color,
                                   int align,  // 0 left, 1 center, 2 right
                                   float box_w,
                                   float box_h,
                                   CPDF_Annot::VerticalAlignment valign,
                                   bool single_line_unbounded) {
  CPDF_RichTextDocument rich_doc;
  rich_doc.body.family = family;
  rich_doc.body.weight = weight;
  rich_doc.body.italic = false;
  rich_doc.body.size = font_size;
  rich_doc.body.color = color;

  CPDF_RichTextParagraph para;
  para.props.align = align == 0 ? CPDF_RichTextParagraphProps::Align::kLeft
                                : (align == 2
                                       ? CPDF_RichTextParagraphProps::Align::kRight
                                       : CPDF_RichTextParagraphProps::Align::kCenter);
  CPDF_RichTextRun run;
  run.text = text;
  para.runs.push_back(std::move(run));
  rich_doc.paragraphs.push_back(std::move(para));

  CPDF_RichTextLayout::Options opts;
  CPDF_RichTextLayout layout(font_map, opts);
  const float layout_w = single_line_unbounded ? 100000.0f : box_w;
  const CFX_FloatRect rect(0.0f, 0.0f, layout_w, std::max(box_h, font_size * 2.0f));
  CPDF_RichTextLayout::Result laid = layout.Arrange(rich_doc, rect, valign);

  fxcrt::ostringstream body;
  appearance_generator::EmitRichTextBody(body, laid, *font_map, rect);
  ByteString body_bytes(body);

  float max_w = 0.0f;
  for (const auto& line : laid.lines) {
    max_w = std::max(max_w, line.width);
  }
  DrawnTextResult out;
  out.width = max_w;
  out.height = laid.content_height;
  out.ops.assign(body_bytes.c_str(), body_bytes.GetLength());
  return out;
}

int NormalizePageRotationDegrees(const JsonValue& spec) {
  const double raw = spec.GetNumber("pageRotation").value_or(0.0);
  if (!std::isfinite(raw)) {
    return 0;
  }
  const long quarter_turns = std::lround(raw / 90.0);
  const int mod = static_cast<int>(((quarter_turns % 4) + 4) % 4);
  return mod * 90;
}

RetainPtr<CPDF_Stream> BuildWatermarkFormXObject(
    CPDF_Document* doc,
    const CFX_FloatRect& crop_box,
    const JsonValue& spec,
    const RetainPtr<CPDF_Stream>& prebuilt_img_stream,
    int prebuilt_img_w,
    int prebuilt_img_h,
    const uint8_t* image_data,
    unsigned long image_size,
    const ByteString& baidu_json,
    CPDF_AnnotFontMap* shared_font_map) {
  const float crop_w = crop_box.Width();
  const float crop_h = crop_box.Height();
  const int page_rotation = NormalizePageRotationDegrees(spec);
  const bool swapped = (page_rotation == 90 || page_rotation == 270);
  const float vis_w = swapped ? crop_h : crop_w;
  const float vis_h = swapped ? crop_w : crop_h;
  const WideString text = spec.GetWide("text").value_or(WideString());
  const WideString family =
      spec.GetWide("fontFamily").value_or(WideString(L"Helvetica"));
  float font_size =
      static_cast<float>(spec.GetNumber("fontSize").value_or(40.0));
  const ByteString color_hex =
      spec.GetUtf8("color").value_or(ByteString("#596577"));
  const float opacity = std::clamp(
      static_cast<float>(spec.GetNumber("opacity").value_or(0.18)), 0.0f, 1.0f);
  const float angle =
      static_cast<float>(spec.GetNumber("angle").value_or(-30.0));
  const ByteString pattern =
      spec.GetUtf8("pattern").value_or(ByteString("tile"));
  const float image_scale = std::clamp(
      static_cast<float>(spec.GetNumber("imageScale").value_or(0.5)), 0.05f,
      1.0f);
  const bool image_appearance =
      spec.GetBool("imageAppearance").value_or(false);

  RetainPtr<CPDF_Dictionary> res =
      pdfium::MakeRetain<CPDF_Dictionary>(doc->GetByteStringPool());
  std::ostringstream cs;

  // Opacity ExtGState
  RetainPtr<CPDF_Dictionary> gs_dict = res->GetOrCreateDictFor("ExtGState");
  RetainPtr<CPDF_Dictionary> gs = gs_dict->GetOrCreateDictFor("GS0");
  gs->SetNewFor<CPDF_Name>("Type", "ExtGState");
  gs->SetNewFor<CPDF_Number>("CA", opacity);
  gs->SetNewFor<CPDF_Number>("ca", opacity);
  cs << "/GS0 gs\n";

  // Optional embedded image XObject
  if (prebuilt_img_stream || (image_data && image_size >= 4)) {
    int img_w = prebuilt_img_w;
    int img_h = prebuilt_img_h;
    RetainPtr<CPDF_Stream> img_stream = prebuilt_img_stream;
    if (!img_stream) {
      img_stream =
          CreateImageXObject(doc, image_data, image_size, &img_w, &img_h);
    }
    if (!img_stream || img_w <= 0 || img_h <= 0) {
      return nullptr;
    }
    RetainPtr<CPDF_Dictionary> form_xobj = res->GetOrCreateDictFor("XObject");
    form_xobj->SetNewFor<CPDF_Reference>("Im0", doc, img_stream->GetObjNum());
    if (image_appearance) {
      cs << "q\n";
      WriteNum(cs, vis_w);
      cs << " 0 0 ";
      WriteNum(cs, vis_h);
      cs << " 0 0 cm\n/Im0 Do\nQ\n";
    } else {
      const float draw_w = vis_w * image_scale;
      const float draw_h =
          draw_w * static_cast<float>(img_h) / static_cast<float>(img_w);
      const float dx = (vis_w - draw_w) * 0.5f;
      const float dy = (vis_h - draw_h) * 0.5f;
      cs << "q\n";
      WriteNum(cs, draw_w);
      cs << " 0 0 ";
      WriteNum(cs, draw_h);
      cs << " ";
      WriteNum(cs, dx);
      cs << " ";
      WriteNum(cs, dy);
      cs << " cm\n/Im0 Do\nQ\n";
    }
  }

  // Vector text watermark (skipped when full-page raster override was painted).
  if (!image_appearance && !text.IsEmpty()) {
    const FX_ARGB color = ParseHexArgb(color_hex, ArgbEncode(255, 89, 101, 119));
    if (font_size <= 0.0f) {
      // Measure at 100pt then fit nicely within 65% of page width.
      DrawnTextResult probe = BuildRichTextAtBox(
          shared_font_map, text, family, 700, 100.0f, color, 1, 100000.0f,
          300.0f, CPDF_Annot::VerticalAlignment::kTop, true);
      const float measured_w = std::max(1.0f, probe.width);
      font_size = std::clamp((vis_w * 65.0f) / measured_w, 8.0f, 160.0f);
    }
    DrawnTextResult text_draw = BuildRichTextAtBox(
        shared_font_map, text, family, 700, font_size, color, 1, 100000.0f,
        font_size * 3.0f, CPDF_Annot::VerticalAlignment::kMiddle, true);
    const float label_w = std::max(1.0f, text_draw.width);
    const float local_box_w = label_w + 4.0f;
    const float local_box_h = font_size * 3.0f;

    // Build inner rotated draw positioned at local center (0, 0).
    // Align RichText middle (local_box_w / 2, local_box_h / 2) to origin.
    DrawnTextResult centered_draw = BuildRichTextAtBox(
        shared_font_map, text, family, 700, font_size, color, 1, local_box_w,
        local_box_h, CPDF_Annot::VerticalAlignment::kMiddle, false);

    // Canvas clockwise angle -> PDF counterclockwise is -angle.
    const double rad = static_cast<double>(-angle) * kPi / 180.0;
    const float c = static_cast<float>(std::cos(rad));
    const float s = static_cast<float>(std::sin(rad));

    auto emit_stamp_at = [&](float cx, float cy_pdf) {
      cs << "q\n";
      WriteNum(cs, c);
      cs << " ";
      WriteNum(cs, s);
      cs << " ";
      WriteNum(cs, -s);
      cs << " ";
      WriteNum(cs, c);
      cs << " ";
      WriteNum(cs, cx);
      cs << " ";
      WriteNum(cs, cy_pdf);
      cs << " cm\n1 0 0 1 ";
      WriteNum(cs, -local_box_w * 0.5f);
      cs << " ";
      WriteNum(cs, -local_box_h * 0.5f);
      cs << " cm\n";
      cs << centered_draw.ops;
      cs << "Q\n";
    };

    if (pattern == "single") {
      emit_stamp_at(vis_w * 0.5f, vis_h * 0.5f);
    } else {
      const float step_x = std::max(160.0f, label_w + 90.0f);
      const float step_y = std::max(110.0f, font_size * 3.6f);
      int row = 0;
      for (float y_down = step_y * 0.5f; y_down < vis_h;
           ++row, y_down += step_y) {
        const float y_pdf = vis_h - y_down;
        const float x_start = step_x * 0.5f + ((row % 2) * step_x * 0.5f);
        for (float x = x_start; x < vis_w; x += step_x) {
          emit_stamp_at(x, y_pdf);
        }
      }
    }
  }

  RetainPtr<CPDF_Dictionary> font_res =
      shared_font_map->CreateFontResourceDict();
  if (font_res) {
    res->SetFor("Font", std::move(font_res));
  }

  RetainPtr<CPDF_Dictionary> form_dict =
      pdfium::MakeRetain<CPDF_Dictionary>(doc->GetByteStringPool());
  form_dict->SetNewFor<CPDF_Name>("Type", "XObject");
  form_dict->SetNewFor<CPDF_Name>("Subtype", "Form");
  form_dict->SetNewFor<CPDF_Number>("FormType", 1);
  RetainPtr<CPDF_Array> bbox = form_dict->SetNewFor<CPDF_Array>("BBox");
  bbox->AppendNew<CPDF_Number>(0.0f);
  bbox->AppendNew<CPDF_Number>(0.0f);
  bbox->AppendNew<CPDF_Number>(vis_w);
  bbox->AppendNew<CPDF_Number>(vis_h);
  RetainPtr<CPDF_Array> mat = form_dict->SetNewFor<CPDF_Array>("Matrix");
  switch (page_rotation) {
    case 90:
      mat->AppendNew<CPDF_Number>(0.0f);
      mat->AppendNew<CPDF_Number>(1.0f);
      mat->AppendNew<CPDF_Number>(-1.0f);
      mat->AppendNew<CPDF_Number>(0.0f);
      mat->AppendNew<CPDF_Number>(crop_box.right);
      mat->AppendNew<CPDF_Number>(crop_box.bottom);
      break;
    case 180:
      mat->AppendNew<CPDF_Number>(-1.0f);
      mat->AppendNew<CPDF_Number>(0.0f);
      mat->AppendNew<CPDF_Number>(0.0f);
      mat->AppendNew<CPDF_Number>(-1.0f);
      mat->AppendNew<CPDF_Number>(crop_box.right);
      mat->AppendNew<CPDF_Number>(crop_box.top);
      break;
    case 270:
      mat->AppendNew<CPDF_Number>(0.0f);
      mat->AppendNew<CPDF_Number>(-1.0f);
      mat->AppendNew<CPDF_Number>(1.0f);
      mat->AppendNew<CPDF_Number>(0.0f);
      mat->AppendNew<CPDF_Number>(crop_box.left);
      mat->AppendNew<CPDF_Number>(crop_box.top);
      break;
    default:
      mat->AppendNew<CPDF_Number>(1.0f);
      mat->AppendNew<CPDF_Number>(0.0f);
      mat->AppendNew<CPDF_Number>(0.0f);
      mat->AppendNew<CPDF_Number>(1.0f);
      mat->AppendNew<CPDF_Number>(crop_box.left);
      mat->AppendNew<CPDF_Number>(crop_box.bottom);
      break;
  }
  form_dict->SetFor("Resources", std::move(res));
  AttachPieceInfo(doc, form_dict.Get(), "Watermark", baidu_json);

  return WriteNewIndirectStream(doc, cs.str(), std::move(form_dict));
}

RetainPtr<CPDF_Stream> BuildBackgroundFormXObject(
    CPDF_Document* doc,
    const CFX_FloatRect& crop_box,
    const JsonValue& spec,
    const RetainPtr<CPDF_Stream>& prebuilt_img_stream,
    int prebuilt_img_w,
    int prebuilt_img_h,
    const uint8_t* image_data,
    unsigned long image_size,
    const ByteString& baidu_json) {
  const float crop_w = crop_box.Width();
  const float crop_h = crop_box.Height();
  RetainPtr<CPDF_Dictionary> res =
      pdfium::MakeRetain<CPDF_Dictionary>(doc->GetByteStringPool());
  std::ostringstream cs;

  if (prebuilt_img_stream || (image_data && image_size >= 4)) {
    int img_w = prebuilt_img_w;
    int img_h = prebuilt_img_h;
    RetainPtr<CPDF_Stream> img_stream = prebuilt_img_stream;
    if (!img_stream) {
      img_stream =
          CreateImageXObject(doc, image_data, image_size, &img_w, &img_h);
    }
    if (!img_stream || img_w <= 0 || img_h <= 0) {
      return nullptr;
    }
    res->GetOrCreateDictFor("XObject")
        ->SetNewFor<CPDF_Reference>("Im0", doc, img_stream->GetObjNum());
    const ByteString fit = spec.GetUtf8("fit").value_or(ByteString("cover"));
    float draw_w = crop_w;
    float draw_h = crop_h;
    float dx = 0.0f;
    float dy = 0.0f;
    if (fit != "stretch") {
      const float sx = crop_w / static_cast<float>(img_w);
      const float sy = crop_h / static_cast<float>(img_h);
      const float s = fit == "contain" ? std::min(sx, sy) : std::max(sx, sy);
      draw_w = static_cast<float>(img_w) * s;
      draw_h = static_cast<float>(img_h) * s;
      dx = (crop_w - draw_w) * 0.5f;
      dy = (crop_h - draw_h) * 0.5f;
    }
    cs << "q\n0 0 ";
    WriteNum(cs, crop_w);
    cs << " ";
    WriteNum(cs, crop_h);
    cs << " re W n\n";
    WriteNum(cs, draw_w);
    cs << " 0 0 ";
    WriteNum(cs, draw_h);
    cs << " ";
    WriteNum(cs, dx);
    cs << " ";
    WriteNum(cs, dy);
    cs << " cm\n/Im0 Do\nQ\n";
  } else {
    const JsonValue* col = spec.Get("color");
    int r = col ? static_cast<int>(col->GetNumber("red").value_or(255.0)) : 255;
    int g =
        col ? static_cast<int>(col->GetNumber("green").value_or(255.0)) : 255;
    int b =
        col ? static_cast<int>(col->GetNumber("blue").value_or(255.0)) : 255;
    int a =
        col ? static_cast<int>(col->GetNumber("alpha").value_or(255.0)) : 255;
    r = std::clamp(r, 0, 255);
    g = std::clamp(g, 0, 255);
    b = std::clamp(b, 0, 255);
    a = std::clamp(a, 0, 255);
    if (a < 255) {
      RetainPtr<CPDF_Dictionary> gs =
          res->GetOrCreateDictFor("ExtGState")->GetOrCreateDictFor("GS0");
      gs->SetNewFor<CPDF_Name>("Type", "ExtGState");
      gs->SetNewFor<CPDF_Number>("CA", static_cast<float>(a) / 255.0f);
      gs->SetNewFor<CPDF_Number>("ca", static_cast<float>(a) / 255.0f);
      cs << "/GS0 gs\n";
    }
    WriteNum(cs, static_cast<float>(r) / 255.0f);
    cs << " ";
    WriteNum(cs, static_cast<float>(g) / 255.0f);
    cs << " ";
    WriteNum(cs, static_cast<float>(b) / 255.0f);
    cs << " rg\n0 0 ";
    WriteNum(cs, crop_w);
    cs << " ";
    WriteNum(cs, crop_h);
    cs << " re f\n";
  }

  RetainPtr<CPDF_Dictionary> form_dict =
      pdfium::MakeRetain<CPDF_Dictionary>(doc->GetByteStringPool());
  form_dict->SetNewFor<CPDF_Name>("Type", "XObject");
  form_dict->SetNewFor<CPDF_Name>("Subtype", "Form");
  form_dict->SetNewFor<CPDF_Number>("FormType", 1);
  RetainPtr<CPDF_Array> bbox = form_dict->SetNewFor<CPDF_Array>("BBox");
  bbox->AppendNew<CPDF_Number>(0.0f);
  bbox->AppendNew<CPDF_Number>(0.0f);
  bbox->AppendNew<CPDF_Number>(crop_w);
  bbox->AppendNew<CPDF_Number>(crop_h);
  RetainPtr<CPDF_Array> mat = form_dict->SetNewFor<CPDF_Array>("Matrix");
  mat->AppendNew<CPDF_Number>(1.0f);
  mat->AppendNew<CPDF_Number>(0.0f);
  mat->AppendNew<CPDF_Number>(0.0f);
  mat->AppendNew<CPDF_Number>(1.0f);
  mat->AppendNew<CPDF_Number>(crop_box.left);
  mat->AppendNew<CPDF_Number>(crop_box.bottom);
  form_dict->SetFor("Resources", std::move(res));
  if (!baidu_json.IsEmpty()) {
    AttachPieceInfo(doc, form_dict.Get(), "Background", baidu_json);
  }

  return WriteNewIndirectStream(doc, cs.str(), std::move(form_dict));
}

RetainPtr<CPDF_Stream> BuildBandTextFormXObject(
    CPDF_Document* doc,
    const CFX_FloatRect& crop_box,
    const JsonValue& spec,
    const JsonValue& page_entry,
    const ByteString& baidu_json,
    CPDF_AnnotFontMap* shared_font_map,
    const ByteString& adbe_subtype) {
  const float crop_w = crop_box.Width();
  const float crop_h = crop_box.Height();
  const WideString family =
      spec.GetWide("fontFamily").value_or(WideString(L"Helvetica"));
  const float font_size =
      std::max(4.0f, static_cast<float>(spec.GetNumber("fontSize").value_or(10.0)));
  const ByteString color_hex =
      spec.GetUtf8("color").value_or(ByteString("#263244"));
  const FX_ARGB color = ParseHexArgb(color_hex, ArgbEncode(255, 38, 50, 68));
  const JsonValue* margins = spec.Get("margins");
  const float m_top =
      margins ? static_cast<float>(margins->GetNumber("top").value_or(36.0))
              : 36.0f;
  const float m_bottom =
      margins ? static_cast<float>(margins->GetNumber("bottom").value_or(36.0))
              : 36.0f;
  const float m_left =
      margins ? static_cast<float>(margins->GetNumber("left").value_or(72.0))
              : 72.0f;
  const float m_right =
      margins ? static_cast<float>(margins->GetNumber("right").value_or(72.0))
              : 72.0f;

  const JsonValue* items = page_entry.Get("items");
  if (!items || items->type != JsonValue::Type::kArray) {
    return nullptr;
  }

  std::ostringstream cs;
  for (const JsonValue& item : items->array) {
    const WideString text = item.GetWide("text").value_or(WideString());
    if (text.IsEmpty()) {
      continue;
    }
    const ByteString band = item.GetUtf8("band").value_or(ByteString("footer"));
    const ByteString align_str =
        item.GetUtf8("align").value_or(ByteString("center"));
    int align = 1;
    if (align_str == "left") {
      align = 0;
    } else if (align_str == "right") {
      align = 2;
    }

    const float usable_w = std::max(12.0f, crop_w - m_left - m_right);
    const float band_h = std::max(14.0f, font_size * 1.8f);
    // In y-up local [0..crop_w, 0..crop_h]:
    // Header sits from y_top = crop_h - m_top down by band_h (clamped >= 0).
    // Footer sits near bottom y = m_bottom (or m_bottom - band_h/2).
    const float box_w = usable_w;
    const float box_h = band_h;
    const float box_x = std::clamp(m_left, 0.0f, std::max(0.0f, crop_w - box_w));
    const float y_down = band == "header"
                             ? std::min(crop_h - box_h, std::max(0.0f, m_top))
                             : std::max(0.0f, crop_h - m_bottom - box_h);
    const float box_y_pdf = crop_h - y_down - box_h;

    DrawnTextResult text_draw = BuildRichTextAtBox(
        shared_font_map, text, family, 400, font_size, color, align, box_w,
        box_h, CPDF_Annot::VerticalAlignment::kMiddle, false);
    if (!text_draw.ops.empty()) {
      cs << "q\n";
      WriteNum(cs, box_x);
      cs << " ";
      WriteNum(cs, box_y_pdf);
      cs << " ";
      WriteNum(cs, box_w);
      cs << " ";
      WriteNum(cs, box_h);
      cs << " re W n\n1 0 0 1 ";
      WriteNum(cs, box_x);
      cs << " ";
      WriteNum(cs, box_y_pdf);
      cs << " cm\n";
      cs << text_draw.ops;
      cs << "Q\n";
    }
  }

  RetainPtr<CPDF_Dictionary> res =
      pdfium::MakeRetain<CPDF_Dictionary>(doc->GetByteStringPool());
  RetainPtr<CPDF_Dictionary> font_res =
      shared_font_map->CreateFontResourceDict();
  if (font_res) {
    res->SetFor("Font", std::move(font_res));
  }

  RetainPtr<CPDF_Dictionary> form_dict =
      pdfium::MakeRetain<CPDF_Dictionary>(doc->GetByteStringPool());
  form_dict->SetNewFor<CPDF_Name>("Type", "XObject");
  form_dict->SetNewFor<CPDF_Name>("Subtype", "Form");
  form_dict->SetNewFor<CPDF_Number>("FormType", 1);
  RetainPtr<CPDF_Array> bbox = form_dict->SetNewFor<CPDF_Array>("BBox");
  bbox->AppendNew<CPDF_Number>(0.0f);
  bbox->AppendNew<CPDF_Number>(0.0f);
  bbox->AppendNew<CPDF_Number>(crop_w);
  bbox->AppendNew<CPDF_Number>(crop_h);
  RetainPtr<CPDF_Array> mat = form_dict->SetNewFor<CPDF_Array>("Matrix");
  mat->AppendNew<CPDF_Number>(1.0f);
  mat->AppendNew<CPDF_Number>(0.0f);
  mat->AppendNew<CPDF_Number>(0.0f);
  mat->AppendNew<CPDF_Number>(1.0f);
  mat->AppendNew<CPDF_Number>(crop_box.left);
  mat->AppendNew<CPDF_Number>(crop_box.bottom);
  form_dict->SetFor("Resources", std::move(res));
  AttachPieceInfo(doc, form_dict.Get(), adbe_subtype, baidu_json);

  return WriteNewIndirectStream(doc, cs.str(), std::move(form_dict));
}

bool HasBalancedQStateAndOuterWrap(const std::string& content) {
  const std::vector<PdfToken> toks = TokenizeContent(content);
  if (toks.empty()) {
    return true;
  }
  int depth = 0;
  for (const auto& tok : toks) {
    if (tok.type == PdfToken::Type::kWord && tok.text == "q") {
      ++depth;
    } else if (tok.type == PdfToken::Type::kWord && tok.text == "Q") {
      --depth;
      if (depth < 0) {
        return false;
      }
    }
  }
  return depth == 0 && toks.front().type == PdfToken::Type::kWord &&
         toks.front().text == "q" &&
         toks.back().type == PdfToken::Type::kWord && toks.back().text == "Q";
}

bool HasBalancedQState(const std::string& content) {
  const std::vector<PdfToken> toks = TokenizeContent(content);
  int depth = 0;
  for (const auto& tok : toks) {
    if (tok.type == PdfToken::Type::kWord && tok.text == "q") {
      ++depth;
    } else if (tok.type == PdfToken::Type::kWord && tok.text == "Q") {
      --depth;
      if (depth < 0) {
        return false;
      }
    }
  }
  return depth == 0;
}

bool RewritePageWithDecoStream(CPDF_Document* doc,
                               CPDF_Dictionary* page_dict,
                               const std::string& base_content,
                               const std::string& deco_chunk,
                               bool prepend_chunk) {
  std::string final_content;
  if (deco_chunk.empty()) {
    final_content = base_content;
  } else {
    std::string trimmed = base_content;
    while (!trimmed.empty() && IsPdfWhitespace(trimmed.back())) {
      trimmed.pop_back();
    }
    if (prepend_chunk) {
      // Background XObject already isolates itself in `q /FmDecoN Do Q`.
      final_content = deco_chunk;
      if (!trimmed.empty()) {
        final_content += trimmed + "\n";
      }
    } else {
      if (!trimmed.empty()) {
        if (HasBalancedQStateAndOuterWrap(trimmed) ||
            (HasBalancedQState(trimmed) && trimmed.size() >= 3 &&
             trimmed.compare(0, 2, "q\n") == 0 &&
             trimmed.compare(trimmed.size() - 2, 2, "\nQ") == 0)) {
          final_content = trimmed + "\n";
        } else {
          final_content = "q\n" + trimmed + "\nQ\n";
        }
      }
      final_content += deco_chunk;
    }
  }
  RetainPtr<CPDF_Stream> new_stream =
      WriteNewIndirectStream(doc, final_content, nullptr);
  if (!new_stream) {
    return false;
  }
  page_dict->SetNewFor<CPDF_Reference>(pdfium::page_object::kContents, doc,
                                       new_stream->GetObjNum());
  return true;
}

struct ParsedDecorationsCall {
  JsonValue spec = JsonValue(JsonValue::Type::kNull);
  std::string kind;
  std::vector<int> page_indices;
  ByteString ocg_name;
  bool as_content = false;
  ByteString shared_metadata;
};

bool ValidateAndParseSetDecorations(FPDF_DOCUMENT doc,
                                    const int* page_indices,
                                    uint32_t page_count,
                                    FPDF_BYTESTRING spec_json,
                                    ParsedDecorationsCall* out) {
  if (!doc || !page_indices || page_count == 0 || !spec_json || !out) {
    return false;
  }
  CPDF_Document* pdf_doc = CPDFDocumentFromFPDFDocument(doc);
  if (!pdf_doc) {
    return false;
  }
  std::optional<JsonValue> spec_opt = JsonReader::Parse(spec_json);
  if (!spec_opt.has_value() || spec_opt->type != JsonValue::Type::kObject) {
    return false;
  }
  const JsonValue& spec = *spec_opt;
  const std::string kind =
      NormalizeKind(spec.GetUtf8("kind").value_or(ByteString()));
  if (kind.empty()) {
    return false;
  }
  const int total_pages = pdf_doc->GetPageCount();
  for (uint32_t i = 0; i < page_count; ++i) {
    if (page_indices[i] < 0 || page_indices[i] >= total_pages) {
      return false;
    }
  }
  const JsonValue* pages_arr = spec.Get("pages");
  if ((kind == "header-footer" || kind == "page-number") &&
      (!pages_arr || pages_arr->type != JsonValue::Type::kArray ||
       pages_arr->array.size() != page_count)) {
    return false;
  }

  out->spec = std::move(*spec_opt);
  out->kind = kind;
  out->page_indices.assign(page_indices, page_indices + page_count);
  out->ocg_name = out->spec.GetUtf8("ocgName").value_or(ByteString());
  out->as_content = out->spec.GetBool("asContent").value_or(false);
  if (!out->as_content) {
    out->shared_metadata =
        out->spec.GetUtf8("metadataJson").value_or(ByteString());
    if (out->shared_metadata.IsEmpty()) {
      std::ostringstream fallback;
      fallback << "{\"kind\":";
      AppendJsonString(fallback, kind.c_str());
      fallback << "}";
      out->shared_metadata = ByteString(fallback.str().c_str());
    }
  }
  return true;
}

void CleanupUnreferencedPrebuiltImage(CPDF_Document* pdf_doc,
                                      RetainPtr<CPDF_Stream> img_stream) {
  if (!pdf_doc || !img_stream) {
    return;
  }
  const uint32_t img_obj_num = img_stream->GetObjNum();
  uint32_t smask_obj_num = 0;
  if (RetainPtr<const CPDF_Dictionary> dict = img_stream->GetDict()) {
    if (RetainPtr<const CPDF_Reference> smask_ref =
            ToReference(dict->GetObjectFor("SMask"))) {
      smask_obj_num = smask_ref->GetRefObjNum();
    }
  }
  img_stream.Reset();
  if (smask_obj_num != 0) {
    pdf_doc->DeleteIndirectObject(smask_obj_num);
  }
  if (img_obj_num != 0) {
    pdf_doc->DeleteIndirectObject(img_obj_num);
  }
}

bool ApplyDecorationsWithImageStream(
    FPDF_DOCUMENT doc,
    const ParsedDecorationsCall& parsed,
    const uint8_t* image_data,
    unsigned long image_size,
    const RetainPtr<CPDF_Stream>& prebuilt_img_stream,
    int prebuilt_img_w,
    int prebuilt_img_h) {
  CPDF_Document* pdf_doc = CPDFDocumentFromFPDFDocument(doc);
  if (!pdf_doc) {
    return false;
  }
  CPDF_DocumentViewScope view_scope(pdf_doc);

  uint32_t ocg_obj_num = 0;
  if (!parsed.ocg_name.IsEmpty()) {
    if (!EPDFBaidu_OCGEnsure(doc, parsed.ocg_name.c_str(), true, &ocg_obj_num)) {
      return false;
    }
  }

  // Cache shared Form XObjects by CropBox key for Watermark and Background!
  std::map<std::string, RetainPtr<CPDF_Stream>> shared_forms;
  const JsonValue* pages_arr = parsed.spec.Get("pages");

  for (size_t i = 0; i < parsed.page_indices.size(); ++i) {
    const int page_index = parsed.page_indices[i];
    RetainPtr<CPDF_Dictionary> page_dict =
        pdf_doc->GetMutablePageDictionary(page_index);
    if (!page_dict) {
      return false;
    }
    const CFX_FloatRect crop_box = ResolvePageCropBox(page_dict.Get());
    RetainPtr<CPDF_Dictionary> own_res =
        MaterializeDirectPageResources(pdf_doc, page_dict.Get());
    RetainPtr<CPDF_Dictionary> xobj_dict = own_res->GetOrCreateDictFor("XObject");

    // 1. Strip any previous decorations of this |kind|.
    const std::string raw_content = ReadPageContentsBytes(page_dict.Get());
    std::vector<ContentRange> all_ranges;
    std::set<std::string> seen_xobjs;
    if (!parsed.as_content) {
      ScanPageDecorationBlocks(pdf_doc, raw_content, xobj_dict.Get(),
                               &all_ranges, &seen_xobjs);
    }
    std::vector<ContentRange> to_strip;
    std::vector<std::string> candidate_xobjs;
    for (const auto& r : all_ranges) {
      if (r.kind == parsed.kind) {
        to_strip.push_back(r);
        if (!r.xobj_name.empty()) {
          candidate_xobjs.push_back(r.xobj_name);
        }
      }
    }
    const std::string cleaned = StripRangesFromContent(raw_content, to_strip);
    PruneUnusedXObjects(own_res.Get(), cleaned, candidate_xobjs);

    // 2. Build or reuse Form XObject for this page.
    RetainPtr<CPDF_Stream> form_stream;
    ByteString artifact_subtype;
    if (parsed.kind == "watermark" || parsed.kind == "background") {
      artifact_subtype =
          parsed.kind == "watermark" ? "Watermark" : "Background";
      const std::string key =
          parsed.kind == "watermark"
              ? MakeBoxCacheKey(crop_box) + ":" +
                    std::to_string(NormalizePageRotationDegrees(parsed.spec))
              : MakeBoxCacheKey(crop_box);
      auto it = shared_forms.find(key);
      if (it != shared_forms.end()) {
        form_stream = it->second;
      } else {
        if (parsed.kind == "watermark") {
          CPDF_AnnotFontMap wm_font_map(
              pdf_doc, nullptr, ByteString(),
              /*allow_registered_fallbacks=*/true,
              CFX_FontRegistry::kInvalidFontId, /*install_dr_entry=*/false,
              CPDF_AnnotFontMap::Owner::kAnnotation);
          form_stream = BuildWatermarkFormXObject(
              pdf_doc, crop_box, parsed.spec, prebuilt_img_stream,
              prebuilt_img_w, prebuilt_img_h, image_data, image_size,
              parsed.shared_metadata, &wm_font_map);
        } else {
          form_stream = BuildBackgroundFormXObject(
              pdf_doc, crop_box, parsed.spec, prebuilt_img_stream,
              prebuilt_img_w, prebuilt_img_h, image_data, image_size,
              parsed.shared_metadata);
        }
        if (!form_stream) {
          return false;
        }
        shared_forms.emplace(key, form_stream);
      }
    } else {
      const JsonValue& entry = pages_arr->array[i];
      ByteString entry_meta =
          entry.GetUtf8("metadataJson").value_or(parsed.shared_metadata);
      artifact_subtype =
          parsed.kind == "page-number"
              ? (entry.GetUtf8("band").value_or(ByteString("footer")) ==
                         "header"
                     ? "Header"
                     : "Footer")
              : "HeaderFooter";
      ByteString adbe_sub = "HeaderFooter";
      CPDF_AnnotFontMap page_font_map(
          pdf_doc, nullptr, ByteString(), /*allow_registered_fallbacks=*/true,
          CFX_FontRegistry::kInvalidFontId, /*install_dr_entry=*/false,
          CPDF_AnnotFontMap::Owner::kAnnotation);
      form_stream = BuildBandTextFormXObject(pdf_doc, crop_box, parsed.spec,
                                             entry, entry_meta, &page_font_map,
                                             adbe_sub);
      if (!form_stream) {
        return false;
      }
    }

    // 3. Attach Form XObject to page /Resources /XObject and emit /Artifact block.
    ByteString xname = NextUniqueResourceKey(
        xobj_dict.Get(), parsed.as_content ? "FmImg" : "FmDeco");
    xobj_dict->SetNewFor<CPDF_Reference>(xname, pdf_doc,
                                         form_stream->GetObjNum());
    ByteString oc_key =
        parsed.as_content
            ? ByteString()
            : EnsurePageOcgResource(pdf_doc, own_res.Get(), ocg_obj_num);

    std::ostringstream deco_chunk;
    if (parsed.as_content) {
      deco_chunk << "q /" << xname.c_str() << " Do Q\n";
    } else {
      deco_chunk << MakeOcgWrapStart(oc_key);
      deco_chunk << "/Artifact << /Type /Pagination /Subtype /"
                 << artifact_subtype.c_str() << " >> BDC\nq /" << xname.c_str()
                 << " Do Q\nEMC\n";
      deco_chunk << MakeOcgWrapEnd(oc_key);
    }

    if (!RewritePageWithDecoStream(
            pdf_doc, page_dict.Get(), cleaned, deco_chunk.str(),
            /*prepend_chunk=*/parsed.kind == "background" &&
                !parsed.as_content)) {
      return false;
    }
  }
  return true;
}

}  // namespace

FPDF_EXPORT void* FPDF_CALLCONV
EPDFBaidu_OCGListToOwnedBuffer(FPDF_DOCUMENT doc, unsigned long* out_size) {
  if (out_size) {
    *out_size = 0;
  }
  CPDF_Document* pdf_doc = CPDFDocumentFromFPDFDocument(doc);
  if (!pdf_doc || !out_size) {
    return nullptr;
  }
  CPDF_DocumentViewScope view_scope(pdf_doc);
  std::vector<OcgEntryInfo> entries = CollectOcgEntries(pdf_doc);
  std::ostringstream os;
  os << '[';
  for (size_t i = 0; i < entries.size(); ++i) {
    if (i > 0) {
      os << ',';
    }
    ByteString utf8 = entries[i].name.ToUTF8();
    os << "{\"objNum\":" << entries[i].obj_num << ",\"name\":";
    AppendJsonString(os, utf8.AsStringView());
    os << ",\"visible\":" << (entries[i].visible ? "true" : "false") << '}';
  }
  os << ']';
  std::string json = os.str();
  auto sp = UNSAFE_BUFFERS(pdfium::span<const uint8_t>(
      reinterpret_cast<const uint8_t*>(json.data()), json.size()));
  return epdf::CopyToOwnedBuffer(sp, out_size);
}

FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_OCGEnsure(FPDF_DOCUMENT doc,
                    FPDF_BYTESTRING name,
                    FPDF_BOOL default_visible,
                    uint32_t* out_obj_num) {
  if (!doc || !name || !*name || !out_obj_num) {
    return false;
  }
  CPDF_Document* pdf_doc = CPDFDocumentFromFPDFDocument(doc);
  if (!pdf_doc) {
    return false;
  }
  CPDF_DocumentViewScope view_scope(pdf_doc);
  const WideString target_name = WideString::FromUTF8(name);
  for (const auto& entry : CollectOcgEntries(pdf_doc)) {
    if (entry.name == target_name) {
      *out_obj_num = entry.obj_num;
      return true;
    }
  }
  RetainPtr<CPDF_Dictionary> root = pdf_doc->GetMutableRoot();
  if (!root) {
    return false;
  }
  RetainPtr<CPDF_Dictionary> ocp = root->GetOrCreateDictFor("OCProperties");
  RetainPtr<CPDF_Array> ocgs = ocp->GetOrCreateArrayFor("OCGs");
  RetainPtr<CPDF_Dictionary> d = ocp->GetOrCreateDictFor("D");
  if (!d->KeyExist("BaseState")) {
    d->SetNewFor<CPDF_Name>("BaseState", "ON");
  }
  RetainPtr<CPDF_Array> order = d->GetOrCreateArrayFor("Order");

  RetainPtr<CPDF_Dictionary> ocg = pdf_doc->NewIndirect<CPDF_Dictionary>();
  if (!ocg) {
    return false;
  }
  ocg->SetNewFor<CPDF_Name>("Type", "OCG");
  ocg->SetNewFor<CPDF_String>("Name", target_name.AsStringView());
  const uint32_t obj_num = ocg->GetObjNum();
  ocgs->AppendNew<CPDF_Reference>(pdf_doc, obj_num);
  order->AppendNew<CPDF_Reference>(pdf_doc, obj_num);
  RetainPtr<CPDF_Array> state_arr =
      d->GetOrCreateArrayFor(default_visible ? "ON" : "OFF");
  state_arr->AppendNew<CPDF_Reference>(pdf_doc, obj_num);

  *out_obj_num = obj_num;
  return true;
}

FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_OCGSetVisible(FPDF_DOCUMENT doc,
                        uint32_t ocg_obj_num,
                        FPDF_BOOL visible) {
  CPDF_Document* pdf_doc = CPDFDocumentFromFPDFDocument(doc);
  if (!pdf_doc || ocg_obj_num == 0) {
    return false;
  }
  CPDF_DocumentViewScope view_scope(pdf_doc);
  RetainPtr<CPDF_Dictionary> root = pdf_doc->GetMutableRoot();
  RetainPtr<CPDF_Dictionary> ocp =
      root ? root->GetMutableDictFor("OCProperties") : nullptr;
  if (!ocp) {
    return false;
  }
  RetainPtr<const CPDF_Array> ocgs = ocp->GetArrayFor("OCGs");
  if (!ArrayContainsRef(ocgs.Get(), ocg_obj_num)) {
    return false;
  }
  RetainPtr<CPDF_Dictionary> d = ocp->GetOrCreateDictFor("D");
  RetainPtr<CPDF_Array> on = d->GetOrCreateArrayFor("ON");
  RetainPtr<CPDF_Array> off = d->GetOrCreateArrayFor("OFF");
  RemoveRefFromArray(on.Get(), ocg_obj_num);
  RemoveRefFromArray(off.Get(), ocg_obj_num);
  (visible ? on : off)->AppendNew<CPDF_Reference>(pdf_doc, ocg_obj_num);
  return true;
}

FPDF_EXPORT void* FPDF_CALLCONV
EPDFBaidu_PageListDecorationsToOwnedBuffer(FPDF_DOCUMENT doc,
                                           int page_index,
                                           unsigned long* out_size) {
  if (out_size) {
    *out_size = 0;
  }
  CPDF_Document* pdf_doc = CPDFDocumentFromFPDFDocument(doc);
  if (!pdf_doc || !out_size || page_index < 0 ||
      page_index >= pdf_doc->GetPageCount()) {
    return nullptr;
  }
  CPDF_DocumentViewScope view_scope(pdf_doc);
  RetainPtr<const CPDF_Dictionary> page_dict =
      pdf_doc->GetPageDictionary(page_index);
  if (!page_dict) {
    return nullptr;
  }
  RetainPtr<const CPDF_Dictionary> res =
      ResolveInheritedPageResources(page_dict.Get());
  RetainPtr<const CPDF_Dictionary> xobj_dict =
      res ? res->GetDictFor("XObject") : nullptr;
  const std::string content = ReadPageContentsBytes(page_dict.Get());

  std::vector<ContentRange> ranges;
  std::set<std::string> seen_xobjs;
  ScanPageDecorationBlocks(pdf_doc, content, xobj_dict.Get(), &ranges,
                           &seen_xobjs);

  std::ostringstream os;
  os << '[';
  bool first = true;
  auto emit_sep = [&]() {
    if (!first) {
      os << ',';
    }
    first = false;
  };
  for (const auto& r : ranges) {
    if (!r.xobj_name.empty() && xobj_dict) {
      RetainPtr<const CPDF_Dictionary> form = ResolveDecorationFormXObjectDict(
          pdf_doc, xobj_dict.Get(), r.xobj_name.c_str());
      if (auto deco = InspectFormXObjectDecoration(form.Get())) {
        emit_sep();
        os << "{\"kind\":";
        AppendJsonString(os, deco->kind.c_str());
        os << ",\"source\":";
        AppendJsonString(os, deco->source.c_str());
        os << ",\"slot\":";
        AppendJsonString(os, deco->slot.c_str());
        os << ",\"subtype\":";
        AppendJsonString(os, deco->subtype.c_str());
        if (!deco->spec_json.empty()) {
          os << ",\"spec\":" << deco->spec_json;
        }
        os << '}';
        continue;
      }
    }
    emit_sep();
    os << "{\"kind\":";
    AppendJsonString(os, r.kind.c_str());
    os << ",\"source\":";
    AppendJsonString(os, r.source.c_str());
    os << ",\"slot\":";
    AppendJsonString(os, ("external:" + r.subtype).c_str());
    os << ",\"subtype\":";
    AppendJsonString(os, r.subtype.c_str());
    os << '}';
  }
  os << ']';
  std::string json = os.str();
  auto sp = UNSAFE_BUFFERS(pdfium::span<const uint8_t>(
      reinterpret_cast<const uint8_t*>(json.data()), json.size()));
  return epdf::CopyToOwnedBuffer(sp, out_size);
}

FPDF_EXPORT void* FPDF_CALLCONV
EPDFBaidu_PageListDecorationsShallowToOwnedBuffer(FPDF_DOCUMENT doc,
                                                  int page_index,
                                                  unsigned long* out_size) {
  if (out_size) {
    *out_size = 0;
  }
  CPDF_Document* pdf_doc = CPDFDocumentFromFPDFDocument(doc);
  if (!pdf_doc || !out_size || page_index < 0 ||
      page_index >= pdf_doc->GetPageCount()) {
    return nullptr;
  }
  CPDF_DocumentViewScope view_scope(pdf_doc);
  RetainPtr<const CPDF_Dictionary> page_dict =
      pdf_doc->GetPageDictionary(page_index);
  if (!page_dict) {
    return nullptr;
  }
  RetainPtr<const CPDF_Dictionary> res =
      ResolveInheritedPageResources(page_dict.Get());
  RetainPtr<const CPDF_Dictionary> xobj_dict =
      res ? res->GetDictFor("XObject") : nullptr;

  std::ostringstream os;
  os << '[';
  bool first = true;
  if (xobj_dict) {
    CPDF_DictionaryLocker locker(xobj_dict);
    for (const auto& kv : locker) {
      RetainPtr<const CPDF_Dictionary> form = ResolveDecorationFormXObjectDict(
          pdf_doc, xobj_dict.Get(), kv.first.AsStringView());
      if (auto deco = InspectFormXObjectDecoration(form.Get())) {
        if (!first) {
          os << ',';
        }
        first = false;
        os << "{\"kind\":";
        AppendJsonString(os, deco->kind.c_str());
        os << ",\"source\":";
        AppendJsonString(os, deco->source.c_str());
        os << ",\"slot\":";
        AppendJsonString(os, deco->slot.c_str());
        os << ",\"subtype\":";
        AppendJsonString(os, deco->subtype.c_str());
        if (!deco->spec_json.empty()) {
          os << ",\"spec\":" << deco->spec_json;
        }
        os << '}';
      }
    }
  }
  os << ']';
  std::string json = os.str();
  auto sp = UNSAFE_BUFFERS(pdfium::span<const uint8_t>(
      reinterpret_cast<const uint8_t*>(json.data()), json.size()));
  return epdf::CopyToOwnedBuffer(sp, out_size);
}

FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_PageSetDecorations(FPDF_DOCUMENT doc,
                             const int* page_indices,
                             uint32_t page_count,
                             FPDF_BYTESTRING spec_json,
                             const uint8_t* image_data,
                             unsigned long image_size) {
  ParsedDecorationsCall parsed;
  if (!ValidateAndParseSetDecorations(doc, page_indices, page_count, spec_json,
                                      &parsed)) {
    return false;
  }
  return ApplyDecorationsWithImageStream(doc, parsed, image_data, image_size,
                                         nullptr, 0, 0);
}

FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_PageSetDecorationsFromPath(FPDF_DOCUMENT doc,
                                     const int* page_indices,
                                     uint32_t page_count,
                                     FPDF_BYTESTRING spec_json,
                                     FPDF_BYTESTRING image_utf8_path,
                                     FPDF_BYTESTRING temp_utf8_path,
                                     FPDF_BYTESTRING smask_temp_utf8_path,
                                     char* out_sha256_hex,
                                     unsigned long sha256_cap,
                                     int* out_status) {
  if (out_status) {
    *out_status = epdf_baidu::kPathStatusIoFailed;
  }
  if (out_sha256_hex && sha256_cap > 0) {
    out_sha256_hex[0] = '\0';
  }
  CPDF_Document* pdf_doc = CPDFDocumentFromFPDFDocument(doc);
  if (!pdf_doc || !image_utf8_path || !image_utf8_path[0] || !temp_utf8_path ||
      !temp_utf8_path[0]) {
    return false;
  }
  ParsedDecorationsCall parsed;
  if (!ValidateAndParseSetDecorations(doc, page_indices, page_count, spec_json,
                                      &parsed) ||
      (parsed.kind != "watermark" && parsed.kind != "background")) {
    if (out_status) {
      *out_status = epdf_baidu::kPathStatusCodecFailed;
    }
    return false;
  }

  int img_w = 0;
  int img_h = 0;
  int stream_status = epdf_baidu::kPathStatusIoFailed;
  RetainPtr<CPDF_Stream> img_stream = epdf_baidu::CreateImageXObjectFromPath(
      pdf_doc, image_utf8_path, temp_utf8_path, smask_temp_utf8_path, &img_w,
      &img_h, out_sha256_hex, sha256_cap, &stream_status);
  if (!img_stream) {
    if (out_status) {
      *out_status = stream_status;
    }
    return false;
  }

  if (!ApplyDecorationsWithImageStream(doc, parsed, nullptr, 0, img_stream,
                                       img_w, img_h)) {
    CleanupUnreferencedPrebuiltImage(pdf_doc, std::move(img_stream));
    if (out_status) {
      *out_status = epdf_baidu::kPathStatusCodecFailed;
    }
    return false;
  }
  if (out_status) {
    *out_status = epdf_baidu::kPathStatusSuccess;
  }
  return true;
}

FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_PageSetDecorationsToTempPath(FPDF_DOCUMENT doc,
                                       const int* page_indices,
                                       uint32_t page_count,
                                       FPDF_BYTESTRING spec_json,
                                       const uint8_t* image_data,
                                       unsigned long image_size,
                                       FPDF_BYTESTRING temp_utf8_path,
                                       FPDF_BYTESTRING smask_temp_utf8_path,
                                       int* out_status) {
  if (out_status) {
    *out_status = epdf_baidu::kPathStatusCodecFailed;
  }
  CPDF_Document* pdf_doc = CPDFDocumentFromFPDFDocument(doc);
  if (!pdf_doc || !image_data || image_size < 4 || !temp_utf8_path ||
      !temp_utf8_path[0]) {
    return false;
  }
  ParsedDecorationsCall parsed;
  if (!ValidateAndParseSetDecorations(doc, page_indices, page_count, spec_json,
                                      &parsed) ||
      (parsed.kind != "watermark" && parsed.kind != "background")) {
    return false;
  }

  int img_w = 0;
  int img_h = 0;
  int stream_status = epdf_baidu::kPathStatusCodecFailed;
  RetainPtr<CPDF_Stream> img_stream =
      epdf_baidu::CreateImageXObjectFromMemoryToTemp(
          pdf_doc, image_data, image_size, temp_utf8_path,
          smask_temp_utf8_path, &img_w, &img_h, &stream_status);
  if (!img_stream) {
    if (out_status) {
      *out_status = stream_status;
    }
    return false;
  }

  if (!ApplyDecorationsWithImageStream(doc, parsed, nullptr, 0, img_stream,
                                       img_w, img_h)) {
    CleanupUnreferencedPrebuiltImage(pdf_doc, std::move(img_stream));
    if (out_status) {
      *out_status = epdf_baidu::kPathStatusCodecFailed;
    }
    return false;
  }
  if (out_status) {
    *out_status = epdf_baidu::kPathStatusSuccess;
  }
  return true;
}

FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_PageRemoveDecorations(FPDF_DOCUMENT doc,
                                const int* page_indices,
                                uint32_t page_count,
                                FPDF_BYTESTRING kind_filter) {
  CPDF_Document* pdf_doc = CPDFDocumentFromFPDFDocument(doc);
  if (!pdf_doc || !page_indices || page_count == 0) {
    return false;
  }
  CPDF_DocumentViewScope view_scope(pdf_doc);
  ByteString filter(kind_filter ? kind_filter : "*");
  const int total_pages = pdf_doc->GetPageCount();
  for (uint32_t i = 0; i < page_count; ++i) {
    if (page_indices[i] < 0 || page_indices[i] >= total_pages) {
      return false;
    }
  }
  for (uint32_t i = 0; i < page_count; ++i) {
    const int page_index = page_indices[i];
    RetainPtr<CPDF_Dictionary> page_dict =
        pdf_doc->GetMutablePageDictionary(page_index);
    if (!page_dict) {
      return false;
    }
    RetainPtr<const CPDF_Dictionary> ro_res =
        page_dict->GetDictFor(pdfium::page_object::kResources);
    if (!ro_res) {
      ro_res = ResolveInheritedPageResources(page_dict.Get());
    }
    RetainPtr<const CPDF_Dictionary> ro_xobj =
        ro_res ? ro_res->GetDictFor("XObject") : nullptr;

    const std::string raw_content = ReadPageContentsBytes(page_dict.Get());
    std::vector<ContentRange> all_ranges;
    std::set<std::string> seen_xobjs;
    ScanPageDecorationBlocks(pdf_doc, raw_content, ro_xobj.Get(), &all_ranges,
                             &seen_xobjs);
    std::vector<ContentRange> to_strip;
    std::vector<std::string> candidate_xobjs;
    for (const auto& r : all_ranges) {
      if (MatchesFilter(r.kind, filter)) {
        to_strip.push_back(r);
        if (!r.xobj_name.empty()) {
          candidate_xobjs.push_back(r.xobj_name);
        }
      }
    }
    if (to_strip.empty()) {
      continue;
    }
    RetainPtr<CPDF_Dictionary> own_res =
        MaterializeDirectPageResources(pdf_doc, page_dict.Get());
    const std::string cleaned = StripRangesFromContent(raw_content, to_strip);
    PruneUnusedXObjects(own_res.Get(), cleaned, candidate_xobjs);
    if (!RewritePageWithDecoStream(pdf_doc, page_dict.Get(), cleaned, "",
                                   false)) {
      return false;
    }
  }
  return true;
}
