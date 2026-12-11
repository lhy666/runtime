// Copyright 2026 Baidu Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "public/epdf_baidu_edit.h"

#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "core/fpdfapi/font/cpdf_font.h"
#include "core/fpdfapi/font/cpdf_type3char.h"
#include "core/fpdfapi/font/cpdf_type3font.h"
#include "core/fpdfapi/page/cpdf_clippath.h"
#include "core/fpdfapi/page/cpdf_form.h"
#include "core/fpdfapi/page/cpdf_formobject.h"
#include "core/fpdfapi/page/cpdf_imageobject.h"
#include "core/fpdfapi/page/cpdf_pageobject.h"
#include "core/fpdfapi/page/cpdf_pageobjectholder.h"
#include "core/fpdfapi/page/cpdf_pathobject.h"
#include "core/fpdfapi/page/cpdf_shadingobject.h"
#include "core/fpdfapi/page/cpdf_textobject.h"
#include "core/fpdfapi/parser/cpdf_document.h"
#include "core/fxcrt/bytestring.h"
#include "core/fxcrt/numerics/safe_conversions.h"
#include "core/fxcrt/retain_ptr.h"
#include "core/fxcrt/span.h"
#include "core/fxcrt/utf16.h"
#include "core/fxcrt/widestring.h"
#include "core/fxge/cfx_face.h"
#include "core/fxge/cfx_font.h"
#include "core/fxge/cfx_fontregistry.h"
#include "core/fxge/cfx_path.h"
#include "core/fxge/dib/cfx_dibitmap.h"
#include "core/fxge/text_char_pos.h"
#include "fpdfsdk/cpdfsdk_helpers.h"
#include "public/fpdf_edit.h"

namespace {

void* AllocOwnedString(const std::string& text, unsigned long* out_size) {
  if (!out_size) {
    return nullptr;
  }
  *out_size = 0;
  if (text.empty() || text.size() > std::numeric_limits<unsigned long>::max()) {
    return nullptr;
  }
  void* buf = std::malloc(text.size() + 1);
  if (!buf) {
    return nullptr;
  }
  std::memcpy(buf, text.data(), text.size());
  static_cast<char*>(buf)[text.size()] = '\0';
  *out_size = static_cast<unsigned long>(text.size());
  return buf;
}

void CalcObjBoundingBox(CPDF_PageObject* obj) {
  switch (obj->GetType()) {
    case CPDF_PageObject::Type::kText:
      break;
    case CPDF_PageObject::Type::kPath:
      obj->AsPath()->CalcBoundingBox();
      break;
    case CPDF_PageObject::Type::kImage:
      obj->AsImage()->CalcBoundingBox();
      break;
    case CPDF_PageObject::Type::kShading:
      obj->AsShading()->CalcBoundingBox();
      break;
    case CPDF_PageObject::Type::kForm:
      obj->AsForm()->CalcBoundingBox();
      break;
  }
}

void MarkFormStreamsDirty(CPDF_FormObject* form_obj) {
  if (!form_obj) {
    return;
  }
  form_obj->SetDirty(true);
  if (CPDF_Form* form = form_obj->form()) {
    form->MarkStreamDirty(0);
    for (const auto& child : *form) {
      if (child) {
        if (child->GetContentStream() == CPDF_PageObject::kNoContentStream) {
          child->SetContentStream(0);
        }
        form->MarkStreamDirty(child->GetContentStream());
      }
    }
    form->NoteObjectsEdited();
  }
}

void* SerializeGlyphOutline(const CFX_Path* path,
                            float advance_em,
                            unsigned long* out_size) {
  if (!out_size) {
    return nullptr;
  }
  std::ostringstream os;
  os << "{\"advance\":" << advance_em << ",\"segments\":[";
  if (path) {
    const auto& pts = path->GetPoints();
    for (size_t i = 0; i < pts.size(); ++i) {
      if (i > 0) {
        os << ',';
      }
      int seg_type = FPDF_SEGMENT_UNKNOWN;
      switch (pts[i].type_) {
        case CFX_Path::Point::Type::kLine:
          seg_type = FPDF_SEGMENT_LINETO;
          break;
        case CFX_Path::Point::Type::kBezier:
          seg_type = FPDF_SEGMENT_BEZIERTO;
          break;
        case CFX_Path::Point::Type::kMove:
          seg_type = FPDF_SEGMENT_MOVETO;
          break;
      }
      os << '[' << seg_type << ',' << pts[i].point_.x << ','
         << pts[i].point_.y << ',' << (pts[i].close_figure_ ? 1 : 0) << ']';
    }
  }
  os << "]}";
  return AllocOwnedString(os.str(), out_size);
}

std::vector<uint32_t> DecodeUtf16CodePoints(FPDF_WIDESTRING text) {
  WideString wide = WideStringFromFPDFWideString(text);
  std::vector<uint32_t> out;
  out.reserve(wide.GetLength());
  for (size_t i = 0; i < wide.GetLength(); ++i) {
    uint32_t unit = static_cast<uint16_t>(wide[i]);
    if (i + 1 < wide.GetLength() && pdfium::IsHighSurrogate(unit) &&
        pdfium::IsLowSurrogate(wide[i + 1])) {
      out.push_back(pdfium::SurrogatePair(wide[i], wide[i + 1]).ToCodePoint());
      ++i;
    } else {
      out.push_back(unit);
    }
  }
  return out;
}

uint32_t FirstScalarOf(const WideString& wide) {
  if (wide.IsEmpty()) {
    return 0;
  }
  if (wide.GetLength() >= 2 && pdfium::IsHighSurrogate(wide[0]) &&
      pdfium::IsLowSurrogate(wide[1])) {
    return pdfium::SurrogatePair(wide[0], wide[1]).ToCodePoint();
  }
  return static_cast<uint32_t>(wide.Front());
}

bool FontHasUsableGlyphForCodePoint(CPDF_Font* cpdf_font, uint32_t code_point) {
  if (!cpdf_font || !pdfium::IsValueInRangeForNumericType<wchar_t>(code_point)) {
    return false;
  }
  const uint32_t char_code =
      cpdf_font->CharCodeFromUnicode(static_cast<wchar_t>(code_point));
  if (char_code == CPDF_Font::kInvalidCharCode) {
    return false;
  }
  if (char_code == 0 && !cpdf_font->IsCIDFont()) {
    WideString decoded = cpdf_font->UnicodeFromCharCode(char_code);
    if (FirstScalarOf(decoded) != code_point) {
      return false;
    }
  }
  if (cpdf_font->IsType3Font()) {
    CPDF_Type3Char* t3 = cpdf_font->AsType3Font()->LoadChar(char_code);
    if (!t3) {
      return false;
    }
    return t3->GetBitmap() != nullptr ||
           (t3->form() && t3->form()->HasPageObjects());
  }
  if (code_point == 0x20) {
    return cpdf_font->GetCharWidth(char_code) > 0;
  }
  static constexpr float kPos = 0.0f;
  std::vector<TextCharPos> pos = cpdf_font->GetCharPosList(
      pdfium::span_from_ref(char_code), pdfium::span_from_ref(kPos), 1.0f);
  if (pos.empty() || pos[0].fallback_font_position_ != -1) {
    return false;
  }
  return pos[0].glyph_index_ > 0;
}

}  // namespace

FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_FormObjInsertObjectAtIndex(FPDF_PAGEOBJECT form_object,
                                     FPDF_PAGEOBJECT page_object,
                                     int index) {
  CPDF_PageObject* form_base = CPDFPageObjectFromFPDFPageObject(form_object);
  CPDF_FormObject* form_obj = form_base ? form_base->AsForm() : nullptr;
  CPDF_PageObject* child = CPDFPageObjectFromFPDFPageObject(page_object);
  if (!form_obj || !form_obj->form() || !child) {
    return 0;
  }

  std::unique_ptr<CPDF_PageObject> holder(child);
  CPDF_Form* form = form_obj->form();
  const size_t count = form->GetPageObjectCount();
  size_t insert_at = count;
  if (index >= 0) {
    insert_at = std::min(static_cast<size_t>(index), count);
  }
  child->SetContentStream(0);
  child->SetDirty(true);
  CalcObjBoundingBox(child);
  if (!form->InsertPageObjectAtIndex(insert_at, std::move(holder))) {
    return 0;
  }
  MarkFormStreamsDirty(form_obj);
  return 1;
}

FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_FormObjMarkDirty(FPDF_PAGEOBJECT form_object) {
  CPDF_PageObject* form_base = CPDFPageObjectFromFPDFPageObject(form_object);
  CPDF_FormObject* form_obj = form_base ? form_base->AsForm() : nullptr;
  if (!form_obj || !form_obj->form()) {
    return 0;
  }
  MarkFormStreamsDirty(form_obj);
  return 1;
}

FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_PageObjCopyClipPath(FPDF_PAGEOBJECT dst_object,
                              FPDF_PAGEOBJECT src_object) {
  CPDF_PageObject* dst = CPDFPageObjectFromFPDFPageObject(dst_object);
  CPDF_PageObject* src = CPDFPageObjectFromFPDFPageObject(src_object);
  if (!dst || !src) {
    return 0;
  }
  if (!src->clip_path().HasRef()) {
    dst->mutable_clip_path().SetNull();
  } else {
    dst->mutable_clip_path().CopyClipPath(src->clip_path());
  }
  dst->SetDirty(true);
  return 1;
}

FPDF_EXPORT FPDF_PAGEOBJECT FPDF_CALLCONV
EPDFBaidu_TextObjClone(FPDF_DOCUMENT document, FPDF_PAGEOBJECT text_object) {
  CPDF_Document* doc = CPDFDocumentFromFPDFDocument(document);
  CPDF_PageObject* base = CPDFPageObjectFromFPDFPageObject(text_object);
  CPDF_TextObject* text_obj = base ? base->AsText() : nullptr;
  if (!doc || !text_obj) {
    return nullptr;
  }
  std::unique_ptr<CPDF_TextObject> cloned = text_obj->Clone();
  if (!cloned) {
    return nullptr;
  }
  cloned->SetDirty(true);
  return FPDFPageObjectFromCPDFPageObject(cloned.release());
}

FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_TextObjGetSpacing(FPDF_PAGEOBJECT text_object,
                            float* out_char_space,
                            float* out_word_space) {
  CPDF_PageObject* base = CPDFPageObjectFromFPDFPageObject(text_object);
  CPDF_TextObject* text_obj = base ? base->AsText() : nullptr;
  if (!text_obj) {
    return 0;
  }
  if (out_char_space) {
    *out_char_space = text_obj->GetCharSpace();
  }
  if (out_word_space) {
    *out_word_space = text_obj->GetWordSpace();
  }
  return 1;
}

FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_TextObjSetSpacing(FPDF_PAGEOBJECT text_object,
                            float char_space,
                            float word_space) {
  CPDF_PageObject* base = CPDFPageObjectFromFPDFPageObject(text_object);
  CPDF_TextObject* text_obj = base ? base->AsText() : nullptr;
  if (!text_obj) {
    return 0;
  }
  text_obj->mutable_text_state().SetCharSpace(char_space);
  text_obj->mutable_text_state().SetWordSpace(word_space);
  text_obj->SetDirty(true);
  return 1;
}

FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_FontCanEncodeText(FPDF_FONT font, FPDF_WIDESTRING text) {
  CPDF_Font* cpdf_font = CPDFFontFromFPDFFont(font);
  if (!cpdf_font || !text) {
    return 0;
  }
  std::vector<uint32_t> code_points = DecodeUtf16CodePoints(text);
  for (uint32_t cp : code_points) {
    if (cp == '\r' || cp == '\n') {
      continue;
    }
    if (!pdfium::IsValueInRangeForNumericType<wchar_t>(cp)) {
      return 0;
    }
    const uint32_t char_code =
        cpdf_font->CharCodeFromUnicode(static_cast<wchar_t>(cp));
    if (char_code == CPDF_Font::kInvalidCharCode) {
      return 0;
    }
    // Space/tabs may have an empty outline; verify positive width & round-trip.
    if (cp == ' ' || cp == '\t') {
      if (cpdf_font->GetCharWidth(char_code) <= 0) {
        return 0;
      }
      continue;
    }
    if (!FontHasUsableGlyphForCodePoint(cpdf_font, cp)) {
      if (cpdf_font->IsEmbedded() || cpdf_font->IsType3Font()) {
        return 0;
      }
      static constexpr float kPos = 0.0f;
      std::vector<TextCharPos> pos = cpdf_font->GetCharPosList(
          pdfium::span_from_ref(char_code), pdfium::span_from_ref(kPos), 1.0f);
      const bool has_fallback_glyph =
          !pos.empty() && pos[0].glyph_index_ > 0 &&
          pos[0].glyph_index_ != static_cast<uint32_t>(-1) &&
          (pos[0].fallback_font_position_ == -1 ||
           cpdf_font->GetFontFallback(pos[0].fallback_font_position_) !=
               nullptr);
      const bool has_unembedded_cid_width =
          cpdf_font->IsCIDFont() && cpdf_font->GetCharWidth(char_code) > 0;
      if (!has_fallback_glyph && !has_unembedded_cid_width) {
        return 0;
      }
    }
    WideString decoded = cpdf_font->UnicodeFromCharCode(char_code);
    if (FirstScalarOf(decoded) != cp) {
      return 0;
    }
  }
  return 1;
}

FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_FontHasGlyph(FPDF_FONT font, uint32_t code_point) {
  CPDF_Font* cpdf_font = CPDFFontFromFPDFFont(font);
  return FontHasUsableGlyphForCodePoint(cpdf_font, code_point) ? 1 : 0;
}

FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_FontIsType3EmptyGlyph(FPDF_FONT font, uint32_t char_code) {
  CPDF_Font* cpdf_font = CPDFFontFromFPDFFont(font);
  if (!cpdf_font || !cpdf_font->IsType3Font()) {
    return 0;
  }
  CPDF_Type3Char* t3 = cpdf_font->AsType3Font()->LoadChar(char_code);
  if (!t3) {
    return 1;
  }
  const bool has_content =
      t3->GetBitmap() != nullptr || (t3->form() && t3->form()->HasPageObjects());
  return has_content ? 0 : 1;
}

FPDF_EXPORT void* FPDF_CALLCONV
EPDFBaidu_FontGetCharProgramOutlineToOwnedBuffer(FPDF_FONT font,
                                                 uint32_t char_code,
                                                 unsigned long* out_size) {
  if (!out_size) {
    return nullptr;
  }
  *out_size = 0;
  CPDF_Font* cpdf_font = CPDFFontFromFPDFFont(font);
  if (!cpdf_font) {
    return nullptr;
  }
  const int gid = cpdf_font->GlyphFromCharCode(char_code, /*pVertGlyph=*/nullptr);
  if (gid < 0) {
    return nullptr;
  }
  CFX_Font* cfx_font = cpdf_font->GetFont();
  if (!cfx_font) {
    return nullptr;
  }
  const CFX_Path* path =
      cfx_font->LoadGlyphPath(static_cast<uint32_t>(gid), /*dest_width=*/0);
  if (!path) {
    return nullptr;
  }
  int tt_w = cfx_font->GetGlyphWidth(static_cast<uint32_t>(gid));
  float advance_em = tt_w > 0 ? static_cast<float>(tt_w) / 1000.0f : 0.0f;
  if (advance_em <= 0.0f) {
    const int raw_width = cpdf_font->GetCharWidth(char_code);
    if (raw_width > 0) {
      advance_em = static_cast<float>(raw_width) / 1000.0f;
    }
  }
  return SerializeGlyphOutline(path, advance_em, out_size);
}

FPDF_EXPORT void* FPDF_CALLCONV
EPDFBaidu_RegisteredFontGetGlyphOutlineToOwnedBuffer(uint32_t font_id,
                                                     uint32_t code_point,
                                                     unsigned long* out_size) {
  if (!out_size) {
    return nullptr;
  }
  *out_size = 0;
  std::unique_ptr<CFX_Font> cfx_font = CFX_FontRegistry::CreateFont(font_id);
  if (!cfx_font) {
    return nullptr;
  }
  RetainPtr<CFX_Face> face = cfx_font->GetFace();
  if (!face) {
    return nullptr;
  }
  face->SelectCharMap(fxge::FontEncoding::kUnicode);
  const int gid = face->GetCharIndex(code_point);
  if (gid <= 0) {
    return nullptr;
  }
  const int width = cfx_font->GetGlyphWidth(static_cast<uint32_t>(gid));
  const float advance_em =
      width > 0 ? static_cast<float>(width) / 1000.0f : 0.0f;
  const CFX_Path* path =
      cfx_font->LoadGlyphPath(static_cast<uint32_t>(gid), /*dest_width=*/0);
  if (!path && advance_em <= 0.0f) {
    return nullptr;
  }
  return SerializeGlyphOutline(path, advance_em, out_size);
}
