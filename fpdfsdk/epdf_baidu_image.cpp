// Copyright 2026 Baidu Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "public/epdf_baidu_image.h"

#include <stdio.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <locale>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "constants/annotation_common.h"
#include "core/fdrm/fx_crypt_sha.h"
#include "core/fpdfapi/page/cpdf_annotcontext.h"
#include "core/fpdfapi/page/cpdf_clippath.h"
#include "core/fpdfapi/page/cpdf_colorstate.h"
#include "core/fpdfapi/page/cpdf_form.h"
#include "core/fpdfapi/page/cpdf_generalstate.h"
#include "core/fpdfapi/page/cpdf_image.h"
#include "core/fpdfapi/page/cpdf_imageobject.h"
#include "core/fpdfapi/page/cpdf_page.h"
#include "core/fpdfapi/page/cpdf_pageobject.h"
#include "core/fpdfapi/parser/cpdf_array.h"
#include "core/fpdfapi/parser/cpdf_dictionary.h"
#include "core/fpdfapi/parser/cpdf_document.h"
#include "core/fpdfapi/parser/cpdf_document_view_scope.h"
#include "core/fpdfapi/parser/cpdf_name.h"
#include "core/fpdfapi/parser/cpdf_number.h"
#include "core/fpdfapi/parser/cpdf_reference.h"
#include "core/fpdfapi/parser/cpdf_stream.h"
#include "core/fpdfapi/parser/cpdf_string.h"
#include "core/fpdfapi/render/cpdf_imagerenderer.h"
#include "core/fpdfapi/render/cpdf_rendercontext.h"
#include "core/fpdfapi/render/cpdf_renderstatus.h"
#include "core/fxcodec/flate/flatemodule.h"
#include "core/fxcodec/jpeg/jpegmodule.h"
#include "core/fxcrt/bytestring.h"
#include "core/fxcrt/cfx_datetime.h"
#include "core/fxcrt/cfx_fileaccess_stream.h"
#include "core/fxcrt/compiler_specific.h"
#include "core/fxcrt/data_vector.h"
#include "core/fxcrt/fx_coordinates.h"
#include "core/fxcrt/retain_ptr.h"
#include "core/fxcrt/span.h"
#include "core/fxge/cfx_renderdevice.h"
#include "core/fxge/dib/cfx_dibitmap.h"
#include "fpdfsdk/cpdfsdk_helpers.h"
#include "fpdfsdk/epdf_baidu_file_stream.h"
#include "fpdfsdk/epdf_baidu_image_stream.h"
#include "fpdfsdk/epdf_baidu_json.h"
#include "png.h"
#include "public/epdf_annot.h"
#include "public/epdf_png.h"

namespace {

constexpr char kBaiduImageEditKey[] = "BaiduImageEdit";
constexpr char kOriginalDrawingKey[] = "OriginalDrawing";

struct Point2D {
  float x;
  float y;
};

void* AllocOwnedCopy(const void* data, size_t size, unsigned long* out_size) {
  if (!out_size) {
    return nullptr;
  }
  *out_size = 0;
  if (!data || size == 0 || size > std::numeric_limits<unsigned long>::max()) {
    return nullptr;
  }
  void* buf = std::malloc(size);
  if (!buf) {
    return nullptr;
  }
  std::memcpy(buf, data, size);
  *out_size = static_cast<unsigned long>(size);
  return buf;
}

void* AllocOwnedString(const ByteString& text, unsigned long* out_size) {
  if (!out_size) {
    return nullptr;
  }
  *out_size = 0;
  if (text.IsEmpty() ||
      text.GetLength() > std::numeric_limits<unsigned long>::max()) {
    return nullptr;
  }
  void* buf = std::malloc(text.GetLength() + 1);
  if (!buf) {
    return nullptr;
  }
  std::memcpy(buf, text.c_str(), text.GetLength());
  static_cast<char*>(buf)[text.GetLength()] = '\0';
  *out_size = static_cast<unsigned long>(text.GetLength());
  return buf;
}

RetainPtr<CFX_DIBitmap> RenderImageObjectBitmap(
    CPDF_Document* doc,
    CPDF_Page* optional_page,
    CPDF_ImageObject* src_image,
    unsigned long max_side) {
  if (!doc || !src_image || !src_image->GetImage()) {
    return nullptr;
  }
  RetainPtr<CPDF_Image> img = src_image->GetImage();
  int nat_w = img->GetPixelWidth();
  int nat_h = img->GetPixelHeight();
  if (nat_w <= 0 || nat_h <= 0) {
    const CFX_Matrix& m = src_image->matrix();
    nat_w = std::max(1, static_cast<int>(std::ceil(std::hypot(m.a, m.c))));
    nat_h = std::max(1, static_cast<int>(std::ceil(std::hypot(m.b, m.d))));
  }

  int out_w = nat_w;
  int out_h = nat_h;
  if (max_side > 0) {
    const int longest = std::max(nat_w, nat_h);
    if (longest > static_cast<int>(max_side)) {
      const double scale = static_cast<double>(max_side) / longest;
      out_w = std::max(1, static_cast<int>(std::lround(nat_w * scale)));
      out_h = std::max(1, static_cast<int>(std::lround(nat_h * scale)));
    }
  }

  CPDF_ImageObject temp_img;
  temp_img.SetImage(img);
  temp_img.SetImageMatrix(
      CFX_Matrix(static_cast<float>(out_w), 0.0f, 0.0f,
                 static_cast<float>(out_h), 0.0f, 0.0f));
  temp_img.mutable_general_state() = src_image->general_state();
  temp_img.mutable_color_state() = src_image->color_state();

  auto result_bitmap = pdfium::MakeRetain<CFX_DIBitmap>();
  if (!result_bitmap->Create(out_w, out_h, FXDIB_Format::kBgra)) {
    return nullptr;
  }
  result_bitmap->Clear(0);

  RetainPtr<CPDF_Dictionary> page_resources =
      optional_page ? optional_page->GetMutablePageResources() : nullptr;
  CPDF_RenderContext context(doc, std::move(page_resources), nullptr);
  std::unique_ptr<CFX_RenderDevice> device =
      CFX_RenderDevice::CreateForBitmap(result_bitmap);
  if (!device) {
    return nullptr;
  }
  CPDF_RenderStatus status(&context, device.get());
  CPDF_ImageRenderer renderer(&status);
  const CFX_Matrix render_matrix(1.0f, 0.0f, 0.0f, -1.0f, 0.0f,
                                 static_cast<float>(out_h));
  if (src_image->clip_path().HasRef()) {
    const CFX_Matrix& img_m = src_image->matrix();
    const float det = img_m.a * img_m.d - img_m.b * img_m.c;
    if (std::fabs(det) > 1e-12f) {
      CFX_Matrix clip_m = img_m.GetInverse();
      clip_m.Concat(CFX_Matrix(static_cast<float>(out_w), 0.0f, 0.0f,
                               static_cast<float>(out_h), 0.0f, 0.0f));
      clip_m.Concat(render_matrix);
      status.ProcessClipPath(src_image->clip_path(), clip_m);
    }
  }
  bool cont = renderer.Start(&temp_img, render_matrix);
  while (cont) {
    cont = renderer.Continue(nullptr);
  }
  if (!renderer.GetResult()) {
    return nullptr;
  }
  return result_bitmap;
}

std::vector<uint8_t> BitmapBgraToRgba(const CFX_DIBitmap* bitmap,
                                      bool mirror_vertical) {
  if (!bitmap || bitmap->GetWidth() <= 0 || bitmap->GetHeight() <= 0) {
    return {};
  }
  const int w = bitmap->GetWidth();
  const int h = bitmap->GetHeight();
  const int pitch = bitmap->GetPitch();
  pdfium::span<const uint8_t> buf = bitmap->GetBuffer();
  std::vector<uint8_t> rgba(static_cast<size_t>(w) * static_cast<size_t>(h) * 4);
  for (int y = 0; y < h; ++y) {
    const int sy = mirror_vertical ? (h - 1 - y) : y;
    const uint8_t* src_row = UNSAFE_BUFFERS(buf.data() + sy * pitch);
    uint8_t* dst_row =
        UNSAFE_BUFFERS(rgba.data() + static_cast<size_t>(y) * w * 4);
    for (int x = 0; x < w; ++x) {
      const uint8_t b = UNSAFE_BUFFERS(src_row[x * 4 + 0]);
      const uint8_t g = UNSAFE_BUFFERS(src_row[x * 4 + 1]);
      const uint8_t r = UNSAFE_BUFFERS(src_row[x * 4 + 2]);
      const uint8_t a = UNSAFE_BUFFERS(src_row[x * 4 + 3]);
      UNSAFE_BUFFERS(dst_row[x * 4 + 0]) = r;
      UNSAFE_BUFFERS(dst_row[x * 4 + 1]) = g;
      UNSAFE_BUFFERS(dst_row[x * 4 + 2]) = b;
      UNSAFE_BUFFERS(dst_row[x * 4 + 3]) = a;
    }
  }
  return rgba;
}

// Locate the current appearance drawing Form XObject stream for a stamp annot.
RetainPtr<const CPDF_Stream> CurrentStampDrawingStream(
    FPDF_ANNOTATION annot,
    CPDF_Document* doc,
    const CPDF_Dictionary* annot_dict,
    unsigned int* out_drawing_objnum) {
  if (out_drawing_objnum) {
    *out_drawing_objnum = 0;
  }
  if (!doc || !annot_dict) {
    return nullptr;
  }
  const unsigned int placed = EPDFAnnot_GetDrawing(annot);
  if (placed != 0) {
    RetainPtr<const CPDF_Stream> placed_stream =
        ToStream(doc->GetOrParseIndirectObject(placed));
    if (placed_stream) {
      if (out_drawing_objnum) {
        *out_drawing_objnum = placed;
      }
      return placed_stream;
    }
  }
  RetainPtr<const CPDF_Dictionary> ap = annot_dict->GetDictFor("AP");
  RetainPtr<const CPDF_Stream> normal_ap = ap ? ap->GetStreamFor("N") : nullptr;
  if (!normal_ap) {
    return nullptr;
  }
  if (out_drawing_objnum) {
    *out_drawing_objnum = normal_ap->GetObjNum();
  }
  return normal_ap;
}

RetainPtr<const CPDF_Stream> FindOriginalDrawingStream(
    FPDF_ANNOTATION annot,
    CPDF_Document* doc,
    const CPDF_Dictionary* annot_dict) {
  unsigned int unused = 0;
  RetainPtr<const CPDF_Stream> current =
      CurrentStampDrawingStream(annot, doc, annot_dict, &unused);
  if (!current) {
    return nullptr;
  }
  RetainPtr<const CPDF_Dictionary> dict = current->GetDict();
  if (RetainPtr<const CPDF_Dictionary> piece =
          dict ? dict->GetDictFor("PieceInfo") : nullptr) {
    if (RetainPtr<const CPDF_Dictionary> edit_dict =
            piece->GetDictFor(kBaiduImageEditKey)) {
      if (RetainPtr<const CPDF_Stream> orig =
              edit_dict->GetStreamFor(kOriginalDrawingKey)) {
        return orig;
      }
    }
  }
  if (RetainPtr<const CPDF_Dictionary> res =
          dict ? dict->GetDictFor("Resources") : nullptr) {
    if (RetainPtr<const CPDF_Dictionary> xobj = res->GetDictFor("XObject")) {
      if (RetainPtr<const CPDF_Stream> orig = xobj->GetStreamFor("BaiduOrig")) {
        return orig;
      }
    }
  }
  return current;
}

void EmitPolygonClip(std::ostringstream& os,
                     const std::vector<Point2D>& pts) {
  if (pts.size() < 3) {
    return;
  }
  os << pts[0].x << ' ' << pts[0].y << " m\n";
  for (size_t i = 1; i < pts.size(); ++i) {
    os << pts[i].x << ' ' << pts[i].y << " l\n";
  }
  os << "h W n\n";
}

void EmitRoundedRectClip(std::ostringstream& os,
                         float w,
                         float h,
                         float tl,
                         float tr,
                         float br,
                         float bl) {
  const float max_r = 0.5f * std::min(w, h);
  tl = std::clamp(tl, 0.0f, max_r);
  tr = std::clamp(tr, 0.0f, max_r);
  br = std::clamp(br, 0.0f, max_r);
  bl = std::clamp(bl, 0.0f, max_r);
  constexpr float kKappa = 0.55228475f;
  // Build clockwise/counter-clockwise contour in PDF Y-up coordinates (0..w, 0..h).
  os << bl << " 0 m\n";
  os << (w - br) << " 0 l\n";
  if (br > 0.0f) {
    os << (w - br + br * kKappa) << " 0 " << w << ' ' << (br - br * kKappa)
       << ' ' << w << ' ' << br << " c\n";
  }
  os << w << ' ' << (h - tr) << " l\n";
  if (tr > 0.0f) {
    os << w << ' ' << (h - tr + tr * kKappa) << ' ' << (w - tr + tr * kKappa)
       << ' ' << h << ' ' << (w - tr) << ' ' << h << " c\n";
  }
  os << tl << ' ' << h << " l\n";
  if (tl > 0.0f) {
    os << (tl - tl * kKappa) << ' ' << h << " 0 " << (h - tl + tl * kKappa)
       << " 0 " << (h - tl) << " c\n";
  }
  os << "0 " << bl << " l\n";
  if (bl > 0.0f) {
    os << "0 " << (bl - bl * kKappa) << ' ' << (bl - bl * kKappa) << " 0 "
       << bl << " 0 c\n";
  }
  os << "h W n\n";
}

void EmitShapeClip(std::ostringstream& os,
                   const ByteString& shape,
                   float w,
                   float h,
                   float corner_radius) {
  if (shape == "ellipse" || shape == "circle") {
    constexpr float kKappa = 0.55228475f;
    const float rx = w * 0.5f;
    const float ry = h * 0.5f;
    const float ox = rx * kKappa;
    const float oy = ry * kKappa;
    os << w << ' ' << ry << " m\n";
    os << w << ' ' << (ry + oy) << ' ' << (rx + ox) << ' ' << h << ' ' << rx
       << ' ' << h << " c\n";
    os << (rx - ox) << ' ' << h << " 0 " << (ry + oy) << " 0 " << ry << " c\n";
    os << "0 " << (ry - oy) << ' ' << (rx - ox) << " 0 " << rx << " 0 c\n";
    os << (rx + ox) << " 0 " << w << ' ' << (ry - oy) << ' ' << w << ' ' << ry
       << " c\n";
    os << "h W n\n";
    return;
  }

  if (shape == "roundRect") {
    const float r =
        corner_radius > 0.0f ? corner_radius : 0.12f * std::min(w, h);
    EmitRoundedRectClip(os, w, h, r, r, r, r);
    return;
  }

  if (shape == "round1Rect") {
    const float r =
        corner_radius > 0.0f ? corner_radius : 0.18f * std::min(w, h);
    EmitRoundedRectClip(os, w, h, 0.0f, r, 0.0f, 0.0f);
    return;
  }

  if (shape == "snip1Rect") {
    const float cut = 0.22f * std::min(w, h);
    EmitPolygonClip(os, {{0, 0}, {w, 0}, {w, h - cut}, {w - cut, h}, {0, h}});
    return;
  }

  if (shape == "triangle") {
    EmitPolygonClip(os, {{0, 0}, {w, 0}, {w * 0.5f, h}});
    return;
  }

  if (shape == "flowChartMerge") {
    EmitPolygonClip(os, {{w * 0.5f, 0}, {w, h}, {0, h}});
    return;
  }

  if (shape == "rtTriangle") {
    EmitPolygonClip(os, {{0, 0}, {w, 0}, {0, h}});
    return;
  }

  if (shape == "diamond") {
    EmitPolygonClip(os, {{w * 0.5f, 0}, {w, h * 0.5f}, {w * 0.5f, h}, {0, h * 0.5f}});
    return;
  }

  if (shape == "hexagon") {
    EmitPolygonClip(os, {{w * 0.25f, 0},
                         {w * 0.75f, 0},
                         {w, h * 0.5f},
                         {w * 0.75f, h},
                         {w * 0.25f, h},
                         {0, h * 0.5f}});
    return;
  }

  if (shape == "pentagon") {
    EmitPolygonClip(os, {{w * 0.2f, 0},
                         {w * 0.8f, 0},
                         {w, h * 0.62f},
                         {w * 0.5f, h},
                         {0, h * 0.62f}});
    return;
  }

  if (shape == "parallelogram") {
    EmitPolygonClip(os, {{0, 0}, {w * 0.78f, 0}, {w, h}, {w * 0.22f, h}});
    return;
  }

  if (shape == "trapezoid") {
    EmitPolygonClip(os, {{0, 0}, {w, 0}, {w * 0.8f, h}, {w * 0.2f, h}});
    return;
  }

  if (shape == "flowChartManualOperation") {
    EmitPolygonClip(os, {{w * 0.2f, 0}, {w * 0.8f, 0}, {w, h}, {0, h}});
    return;
  }

  if (shape == "flowChartDelay") {
    const float r = h * 0.5f;
    EmitRoundedRectClip(os, w, h, 0.0f, r, r, 0.0f);
    return;
  }

  if (shape == "star5") {
    std::vector<Point2D> pts;
    pts.reserve(10);
    const float cx = w * 0.5f;
    const float cy = h * 0.5f;
    const float outer_rx = w * 0.5f;
    const float outer_ry = h * 0.5f;
    const float inner_rx = outer_rx * 0.382f;
    const float inner_ry = outer_ry * 0.382f;
    constexpr float kPi = 3.14159265358979323846f;
    for (int i = 0; i < 10; ++i) {
      const float angle = kPi * 0.5f + static_cast<float>(i) * (kPi / 5.0f);
      const bool outer = (i % 2) == 0;
      const float rx = outer ? outer_rx : inner_rx;
      const float ry = outer ? outer_ry : inner_ry;
      pts.push_back({cx + rx * std::cos(angle), cy + ry * std::sin(angle)});
    }
    EmitPolygonClip(os, pts);
    return;
  }

  if (shape == "heart") {
    os << (w * 0.5f) << ' ' << (h * 0.06f) << " m\n";
    os << (w * 0.96f) << ' ' << (h * 0.42f) << ' ' << (w * 1.02f) << ' '
       << (h * 0.78f) << ' ' << (w * 0.74f) << ' ' << (h * 0.94f) << " c\n";
    os << (w * 0.58f) << ' ' << (h * 1.02f) << ' ' << (w * 0.5f) << ' '
       << (h * 0.84f) << ' ' << (w * 0.5f) << ' ' << (h * 0.76f) << " c\n";
    os << (w * 0.5f) << ' ' << (h * 0.84f) << ' ' << (w * 0.42f) << ' '
       << (h * 1.02f) << ' ' << (w * 0.26f) << ' ' << (h * 0.94f) << " c\n";
    os << (-w * 0.02f) << ' ' << (h * 0.78f) << ' ' << (w * 0.04f) << ' '
       << (h * 0.42f) << ' ' << (w * 0.5f) << ' ' << (h * 0.06f) << " c\n";
    os << "h W n\n";
    return;
  }

  if (corner_radius > 0.0f) {
    EmitRoundedRectClip(os, w, h, corner_radius, corner_radius, corner_radius,
                        corner_radius);
  } else {
    os << "0 0 " << w << ' ' << h << " re W n\n";
  }
}

RetainPtr<CPDF_Dictionary> BuildFeatherExtGState(CPDF_Document* doc,
                                                 float w,
                                                 float h,
                                                 float soften) {
  if (!doc || soften <= 0.0f || w <= 0.0f || h <= 0.0f) {
    return nullptr;
  }
  constexpr int kGrid = 64;
  std::vector<uint8_t> lum(static_cast<size_t>(kGrid) * kGrid);
  const float inset_x = std::min(0.45f, soften / w);
  const float inset_y = std::min(0.45f, soften / h);
  for (int y = 0; y < kGrid; ++y) {
    const float ny = (static_cast<float>(y) + 0.5f) / kGrid;
    const float edge_y = std::min(ny, 1.0f - ny);
    const float ay =
        inset_y > 1e-4f ? std::clamp(edge_y / inset_y, 0.0f, 1.0f) : 1.0f;
    for (int x = 0; x < kGrid; ++x) {
      const float nx = (static_cast<float>(x) + 0.5f) / kGrid;
      const float edge_x = std::min(nx, 1.0f - nx);
      const float ax =
          inset_x > 1e-4f ? std::clamp(edge_x / inset_x, 0.0f, 1.0f) : 1.0f;
      const float alpha = std::min(ax, ay);
      const float smooth = alpha * alpha * (3.0f - 2.0f * alpha);
      lum[static_cast<size_t>(y) * kGrid + x] =
          static_cast<uint8_t>(std::lround(smooth * 255.0f));
    }
  }

  auto img_dict = doc->New<CPDF_Dictionary>();
  img_dict->SetNewFor<CPDF_Name>("Type", "XObject");
  img_dict->SetNewFor<CPDF_Name>("Subtype", "Image");
  img_dict->SetNewFor<CPDF_Number>("Width", kGrid);
  img_dict->SetNewFor<CPDF_Number>("Height", kGrid);
  img_dict->SetNewFor<CPDF_Number>("BitsPerComponent", 8);
  img_dict->SetNewFor<CPDF_Name>("ColorSpace", "DeviceGray");
  auto img_stream = doc->NewIndirect<CPDF_Stream>(
      DataVector<uint8_t>(lum.begin(), lum.end()), std::move(img_dict));

  std::ostringstream form_os;
  form_os << "q " << w << " 0 0 " << h << " 0 0 cm /MaskImg Do Q\n";
  const std::string form_body = form_os.str();
  auto mask_form_dict = doc->New<CPDF_Dictionary>();
  mask_form_dict->SetNewFor<CPDF_Name>("Type", "XObject");
  mask_form_dict->SetNewFor<CPDF_Name>("Subtype", "Form");
  mask_form_dict->SetRectFor("BBox", CFX_FloatRect(0.0f, 0.0f, w, h));
  auto group = mask_form_dict->SetNewFor<CPDF_Dictionary>("Group");
  group->SetNewFor<CPDF_Name>("Type", "Group");
  group->SetNewFor<CPDF_Name>("S", "Transparency");
  group->SetNewFor<CPDF_Name>("CS", "DeviceGray");
  auto res = mask_form_dict->SetNewFor<CPDF_Dictionary>("Resources");
  auto xobj = res->SetNewFor<CPDF_Dictionary>("XObject");
  xobj->SetNewFor<CPDF_Reference>("MaskImg", doc, img_stream->GetObjNum());
  auto mask_form = doc->NewIndirect<CPDF_Stream>(
      DataVector<uint8_t>(form_body.begin(), form_body.end()),
      std::move(mask_form_dict));

  auto smask_dict = doc->New<CPDF_Dictionary>();
  smask_dict->SetNewFor<CPDF_Name>("Type", "Mask");
  smask_dict->SetNewFor<CPDF_Name>("S", "Luminosity");
  smask_dict->SetNewFor<CPDF_Reference>("G", doc, mask_form->GetObjNum());

  auto gs_dict = doc->New<CPDF_Dictionary>();
  gs_dict->SetNewFor<CPDF_Name>("Type", "ExtGState");
  gs_dict->SetFor("SMask", std::move(smask_dict));
  return gs_dict;
}

}  // namespace

FPDF_EXPORT void* FPDF_CALLCONV
EPDFBaidu_ImageObjExtractRgbaToOwnedBuffer(FPDF_DOCUMENT document,
                                           FPDF_PAGE page,
                                           FPDF_PAGEOBJECT image_object,
                                           unsigned long max_side,
                                           FPDF_BOOL mirror_vertical,
                                           int* out_width,
                                           int* out_height,
                                           unsigned long* out_size) {
  if (out_width) {
    *out_width = 0;
  }
  if (out_height) {
    *out_height = 0;
  }
  if (out_size) {
    *out_size = 0;
  }
  ScopedFPDFDocumentView doc_view(document);
  CPDF_Document* doc = CPDFDocumentFromFPDFDocument(document);
  CPDF_Page* optional_page = CPDFPageFromFPDFPage(page);
  CPDF_PageObject* base_obj = CPDFPageObjectFromFPDFPageObject(image_object);
  CPDF_ImageObject* img_obj = base_obj ? base_obj->AsImage() : nullptr;
  if (!doc || !img_obj || !out_size ||
      (optional_page && optional_page->GetDocument() != doc)) {
    return nullptr;
  }

  RetainPtr<CFX_DIBitmap> bitmap =
      RenderImageObjectBitmap(doc, optional_page, img_obj, max_side);
  if (!bitmap) {
    return nullptr;
  }
  std::vector<uint8_t> rgba =
      BitmapBgraToRgba(bitmap.Get(), mirror_vertical != 0);
  if (rgba.empty()) {
    return nullptr;
  }
  if (out_width) {
    *out_width = bitmap->GetWidth();
  }
  if (out_height) {
    *out_height = bitmap->GetHeight();
  }
  return AllocOwnedCopy(rgba.data(), rgba.size(), out_size);
}

FPDF_EXPORT void* FPDF_CALLCONV
EPDFBaidu_ImageObjExtractPngToOwnedBuffer(FPDF_DOCUMENT document,
                                          FPDF_PAGE page,
                                          FPDF_PAGEOBJECT image_object,
                                          unsigned long max_side,
                                          FPDF_BOOL mirror_vertical,
                                          int* out_width,
                                          int* out_height,
                                          unsigned long* out_size) {
  if (out_width) {
    *out_width = 0;
  }
  if (out_height) {
    *out_height = 0;
  }
  if (out_size) {
    *out_size = 0;
  }
  ScopedFPDFDocumentView doc_view(document);
  CPDF_Document* doc = CPDFDocumentFromFPDFDocument(document);
  CPDF_Page* optional_page = CPDFPageFromFPDFPage(page);
  CPDF_PageObject* base_obj = CPDFPageObjectFromFPDFPageObject(image_object);
  CPDF_ImageObject* img_obj = base_obj ? base_obj->AsImage() : nullptr;
  if (!doc || !img_obj || !out_size ||
      (optional_page && optional_page->GetDocument() != doc)) {
    return nullptr;
  }

  RetainPtr<CFX_DIBitmap> bitmap =
      RenderImageObjectBitmap(doc, optional_page, img_obj, max_side);
  if (!bitmap) {
    return nullptr;
  }
  std::vector<uint8_t> rgba =
      BitmapBgraToRgba(bitmap.Get(), mirror_vertical != 0);
  if (rgba.empty()) {
    return nullptr;
  }

  uint8_t* png_ptr = nullptr;
  const size_t png_size = EPDF_PNG_EncodeRGBA(
      rgba.data(), bitmap->GetWidth(), bitmap->GetHeight(),
      bitmap->GetWidth() * 4, /*compression=*/6, &png_ptr);
  if (!png_ptr || png_size == 0 ||
      png_size > std::numeric_limits<unsigned long>::max()) {
    std::free(png_ptr);
    return nullptr;
  }
  if (out_width) {
    *out_width = bitmap->GetWidth();
  }
  if (out_height) {
    *out_height = bitmap->GetHeight();
  }
  *out_size = static_cast<unsigned long>(png_size);
  return png_ptr;
}

FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_AnnotApplyVectorImageEdit(FPDF_DOCUMENT document,
                                    FPDF_ANNOTATION annot,
                                    FPDF_BYTESTRING edit_json) {
  ScopedFPDFDocumentView doc_view(document);
  CPDF_Document* doc = CPDFDocumentFromFPDFDocument(document);
  CPDF_AnnotContext* ctx = CPDFAnnotContextFromFPDFAnnotation(annot);
  if (!doc || !ctx || !edit_json) {
    return 0;
  }
  std::optional<epdf_baidu::JsonValue> parsed =
      epdf_baidu::JsonReader::Parse(edit_json);
  if (!parsed || parsed->type != epdf_baidu::JsonValue::Type::kObject) {
    return 0;
  }

  RetainPtr<const CPDF_Stream> orig_form =
      FindOriginalDrawingStream(annot, doc, ctx->GetAnnotDict());
  if (!orig_form) {
    return 0;
  }
  RetainPtr<const CPDF_Stream> orig_stream = orig_form;
  if (orig_stream->GetObjNum() == 0) {
    RetainPtr<CPDF_Object> cloned = orig_stream->Clone();
    doc->AddIndirectObject(cloned);
    orig_stream = ToStream(cloned);
  }
  CFX_FloatRect orig_bbox =
      orig_stream->GetDict()
          ? orig_stream->GetDict()->GetRectFor("BBox")
          : CFX_FloatRect(0.0f, 0.0f, 100.0f, 100.0f);
  orig_bbox.Normalize();
  const float orig_w = std::max(1.0f, orig_bbox.Width());
  const float orig_h = std::max(1.0f, orig_bbox.Height());

  float crop_x = 0.0f;
  float crop_y = 0.0f;
  float crop_w = 1.0f;
  float crop_h = 1.0f;
  if (const epdf_baidu::JsonValue* crop_val = parsed->Get("crop");
      crop_val && crop_val->type == epdf_baidu::JsonValue::Type::kObject) {
    crop_w = std::clamp(
        static_cast<float>(crop_val->GetNumber("width").value_or(1.0)), 0.01f,
        1.0f);
    crop_h = std::clamp(
        static_cast<float>(crop_val->GetNumber("height").value_or(1.0)), 0.01f,
        1.0f);
    crop_x = std::clamp(
        static_cast<float>(crop_val->GetNumber("x").value_or(0.0)), 0.0f,
        1.0f - crop_w);
    crop_y = std::clamp(
        static_cast<float>(crop_val->GetNumber("y").value_or(0.0)), 0.0f,
        1.0f - crop_h);
  }

  const ByteString shape = parsed->GetUtf8("shape").value_or("rect");
  const bool flip_h = parsed->GetBool("flipHorizontal").value_or(false);
  const bool flip_v = parsed->GetBool("flipVertical").value_or(false);
  const float corner_radius =
      std::max(0.0f, static_cast<float>(
                         parsed->GetNumber("cornerRadius").value_or(0.0)));
  const float soften = std::clamp(
      static_cast<float>(parsed->GetNumber("soften").value_or(0.0)), 0.0f,
      50.0f);

  float form_w = orig_w * crop_w;
  float form_h = orig_h * crop_h;
  if (auto bw = parsed->GetNumber("boxWidth"); bw && *bw > 1.0) {
    form_w = static_cast<float>(*bw);
  }
  if (auto bh = parsed->GetNumber("boxHeight"); bh && *bh > 1.0) {
    form_h = static_cast<float>(*bh);
  }
  form_w = std::max(1.0f, form_w);
  form_h = std::max(1.0f, form_h);

  const float sx = form_w / (orig_w * crop_w);
  const float sy = form_h / (orig_h * crop_h);
  // Top-down crop_y -> PDF Y-up crop bottom in orig_bbox space:
  const float vis_left = orig_bbox.left + crop_x * orig_w;
  const float vis_bottom = orig_bbox.bottom + (1.0f - crop_y - crop_h) * orig_h;
  const float a = flip_h ? -sx : sx;
  const float d = flip_v ? -sy : sy;
  const float e = flip_h ? (form_w + sx * vis_left) : (-sx * vis_left);
  const float f = flip_v ? (form_h + sy * vis_bottom) : (-sy * vis_bottom);

  std::ostringstream cs;
  cs << "q\n";
  EmitShapeClip(cs, shape, form_w, form_h, corner_radius);
  RetainPtr<CPDF_Dictionary> gs_feather =
      BuildFeatherExtGState(doc, form_w, form_h, soften);
  if (gs_feather) {
    cs << "/GSFeather gs\n";
  }
  cs << a << " 0 0 " << d << ' ' << e << ' ' << f << " cm\n";
  cs << "/BaiduOrig Do\n";
  cs << "Q\n";
  const std::string body = cs.str();

  auto form_dict = doc->New<CPDF_Dictionary>();
  form_dict->SetNewFor<CPDF_Name>("Type", "XObject");
  form_dict->SetNewFor<CPDF_Name>("Subtype", "Form");
  form_dict->SetRectFor("BBox", CFX_FloatRect(0.0f, 0.0f, form_w, form_h));
  auto res = form_dict->SetNewFor<CPDF_Dictionary>("Resources");
  auto xobj = res->SetNewFor<CPDF_Dictionary>("XObject");
  xobj->SetNewFor<CPDF_Reference>("BaiduOrig", doc, orig_stream->GetObjNum());
  if (gs_feather) {
    auto ext_gs = res->SetNewFor<CPDF_Dictionary>("ExtGState");
    ext_gs->SetFor("GSFeather", std::move(gs_feather));
  }

  auto piece_info = form_dict->SetNewFor<CPDF_Dictionary>("PieceInfo");
  auto baidu_dict = piece_info->SetNewFor<CPDF_Dictionary>(kBaiduImageEditKey);
  CFX_DateTime now = CFX_DateTime::Now();
  baidu_dict->SetNewFor<CPDF_String>(
      "LastModified",
      ByteString::Format("D:%d%02d%02d%02d%02d%02dZ", now.GetYear(),
                         now.GetMonth(), now.GetDay(), now.GetHour(),
                         now.GetMinute(), now.GetSecond()));
  baidu_dict->SetNewFor<CPDF_Reference>(kOriginalDrawingKey, doc,
                                        orig_stream->GetObjNum());
  baidu_dict->SetNewFor<CPDF_String>("Private", ByteString(edit_json));

  RetainPtr<CPDF_Stream> new_form = doc->NewIndirect<CPDF_Stream>(
      DataVector<uint8_t>(body.begin(), body.end()), std::move(form_dict));
  if (!new_form) {
    return 0;
  }
  return EPDFAnnot_SetDrawing(annot, new_form->GetObjNum(),
                              EPDF_STAMP_FIT_STRETCH)
             ? 1
             : 0;
}

FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_AnnotResetVectorImageEdit(FPDF_DOCUMENT document,
                                    FPDF_ANNOTATION annot) {
  ScopedFPDFDocumentView doc_view(document);
  CPDF_Document* doc = CPDFDocumentFromFPDFDocument(document);
  CPDF_AnnotContext* ctx = CPDFAnnotContextFromFPDFAnnotation(annot);
  if (!doc || !ctx) {
    return 0;
  }
  RetainPtr<const CPDF_Stream> orig =
      FindOriginalDrawingStream(annot, doc, ctx->GetAnnotDict());
  if (!orig || orig->GetObjNum() == 0) {
    return 0;
  }
  return EPDFAnnot_SetDrawing(annot, orig->GetObjNum(), EPDF_STAMP_FIT_STRETCH)
             ? 1
             : 0;
}

FPDF_EXPORT void* FPDF_CALLCONV
EPDFBaidu_AnnotGetVectorImageEditToOwnedBuffer(FPDF_ANNOTATION annot,
                                               unsigned long* out_size) {
  if (out_size) {
    *out_size = 0;
  }
  ScopedFPDFAnnotationView annot_view(annot);
  CPDF_AnnotContext* ctx = CPDFAnnotContextFromFPDFAnnotation(annot);
  if (!ctx || !out_size || !ctx->GetPage() || !ctx->GetPage()->GetDocument()) {
    return nullptr;
  }
  CPDF_Document* doc = ctx->GetPage()->GetDocument();
  unsigned int unused = 0;
  RetainPtr<const CPDF_Stream> current =
      CurrentStampDrawingStream(annot, doc, ctx->GetAnnotDict(), &unused);
  if (!current || !current->GetDict()) {
    return nullptr;
  }
  RetainPtr<const CPDF_Dictionary> piece =
      current->GetDict()->GetDictFor("PieceInfo");
  RetainPtr<const CPDF_Dictionary> baidu =
      piece ? piece->GetDictFor(kBaiduImageEditKey) : nullptr;
  if (!baidu || !baidu->KeyExist("Private")) {
    return nullptr;
  }
  const ByteString json = baidu->GetByteStringFor("Private");
  return AllocOwnedString(json, out_size);
}

FPDF_EXPORT void* FPDF_CALLCONV
EPDFBaidu_AnnotExtractVectorImageOriginalPngToOwnedBuffer(
    FPDF_DOCUMENT document,
    FPDF_ANNOTATION annot,
    int* out_width,
    int* out_height,
    unsigned long* out_size) {
  if (out_width) {
    *out_width = 0;
  }
  if (out_height) {
    *out_height = 0;
  }
  if (out_size) {
    *out_size = 0;
  }
  ScopedFPDFDocumentView doc_view(document);
  CPDF_Document* doc = CPDFDocumentFromFPDFDocument(document);
  CPDF_AnnotContext* ctx = CPDFAnnotContextFromFPDFAnnotation(annot);
  if (!doc || !ctx || !out_size) {
    return nullptr;
  }
  RetainPtr<const CPDF_Stream> orig =
      FindOriginalDrawingStream(annot, doc, ctx->GetAnnotDict());
  if (!orig) {
    return nullptr;
  }

  // If the canonical drawing Form XObject contains a raster image (standard for
  // inserted PNG/JPEG images), decode that image directly at native resolution.
  auto form = std::make_unique<CPDF_Form>(
      doc, nullptr, pdfium::WrapRetain(const_cast<CPDF_Stream*>(orig.Get())));
  form->ParseContent();
  CPDF_ImageObject* sole_image = nullptr;
  int count = 0;
  for (const auto& obj : *form) {
    if (!obj) {
      continue;
    }
    ++count;
    if (obj->IsImage() && !sole_image) {
      sole_image = obj->AsImage();
    }
  }
  if (count == 1 && sole_image && sole_image->GetImage()) {
    return EPDFBaidu_ImageObjExtractPngToOwnedBuffer(
        document, nullptr, FPDFPageObjectFromCPDFPageObject(sole_image),
        /*max_side=*/0, /*mirror_horizontal=*/0, out_width, out_height,
        out_size);
  }
  // Fallback for vector/multi-object stamp drawings: render the original
  // Form XObject at 1:1 bbox points into RGBA and encode PNG.
  CFX_FloatRect bbox = orig->GetDict()
                           ? orig->GetDict()->GetRectFor("BBox")
                           : CFX_FloatRect(0.0f, 0.0f, 100.0f, 100.0f);
  bbox.Normalize();
  const int w = std::max(1, static_cast<int>(std::ceil(bbox.Width())));
  const int h = std::max(1, static_cast<int>(std::ceil(bbox.Height())));
  auto bitmap = pdfium::MakeRetain<CFX_DIBitmap>();
  if (!bitmap->Create(w, h, FXDIB_Format::kBgra)) {
    return nullptr;
  }
  bitmap->Clear(0);
  CPDF_RenderContext context(doc, nullptr, nullptr);
  context.AppendLayer(form.get(), CFX_Matrix(1, 0, 0, -1, -bbox.left, bbox.top));
  std::unique_ptr<CFX_RenderDevice> device =
      CFX_RenderDevice::CreateForBitmap(bitmap);
  if (!device) {
    return nullptr;
  }
  context.Render(device.get(), nullptr, nullptr, nullptr);
  std::vector<uint8_t> rgba = BitmapBgraToRgba(bitmap.Get(), false);
  uint8_t* png_ptr = nullptr;
  const size_t png_size = EPDF_PNG_EncodeRGBA(
      rgba.data(), w, h, w * 4, /*compression=*/6, &png_ptr);
  if (!png_ptr || png_size == 0 ||
      png_size > std::numeric_limits<unsigned long>::max()) {
    std::free(png_ptr);
    return nullptr;
  }
  if (out_width) {
    *out_width = w;
  }
  if (out_height) {
    *out_height = h;
  }
  *out_size = static_cast<unsigned long>(png_size);
  return png_ptr;
}

namespace {

using epdf_baidu::CloseOutputStream;
using epdf_baidu::kImageMimeJpeg;
using epdf_baidu::kImageMimePng;
using epdf_baidu::kImageMimeUnsupported;
using epdf_baidu::FastStreamFingerprintSha256;
using epdf_baidu::kPathExtractChunkBytes;
using epdf_baidu::kPathIngestChunkBytes;
using epdf_baidu::kPathStatusCodecFailed;
using epdf_baidu::kPathStatusIoFailed;
using epdf_baidu::kPathStatusSuccess;
using epdf_baidu::MakeSizeNumber;
using epdf_baidu::OpenBinaryFile;
using epdf_baidu::SelfDeletingFileStream;
using epdf_baidu::UnlinkUtf8File;
using epdf_baidu::WriteSha256Hex;

constexpr uint8_t kPngSignature[8] = {0x89, 0x50, 0x4E, 0x47,
                                      0x0D, 0x0A, 0x1A, 0x0A};

constexpr uint64_t kMaxInterlacedDecodeBytes = 1024ULL * 1024ULL * 1024ULL;
constexpr size_t kMaxCompactJpegHeaderBytes = 512 * 1024;
constexpr float kMaxDrawingSize = 14400.0f;
constexpr uint64_t kSkipFullInflateAboveBytes = 64ULL * 1024ULL * 1024ULL;
constexpr uint64_t kPreviewMipThresholdBytes = 32ULL * 1024ULL * 1024ULL;
constexpr uint32_t kPreviewMipMaxEdge = 2048;

uint8_t ComputePreviewMipSkipLevels(uint32_t w, uint32_t h) {
  uint8_t skip = 0;
  while (((w >> skip) > kPreviewMipMaxEdge || (h >> skip) > kPreviewMipMaxEdge) &&
         (w >> (skip + 1)) >= 1 && (h >> (skip + 1)) >= 1 && skip < 8) {
    ++skip;
  }
  return skip;
}

uint32_t ReadBe32(pdfium::span<const uint8_t> b) {
  return (static_cast<uint32_t>(b[0]) << 24) |
         (static_cast<uint32_t>(b[1]) << 16) |
         (static_cast<uint32_t>(b[2]) << 8) |
         static_cast<uint32_t>(b[3]);
}

struct ImageByteSource {
  FILE* fp = nullptr;
  const uint8_t* mem = nullptr;
  size_t mem_size = 0;
  size_t mem_pos = 0;
  CryptSha2Context sha256 = {};
  bool track_sha = false;
  bool io_error = false;

  bool Reset(bool enable_sha) {
    io_error = false;
    track_sha = enable_sha;
    if (track_sha) {
      CryptSha256Start(&sha256);
    }
    if (fp) {
      if (fseek(fp, 0, SEEK_SET) != 0) {
        io_error = true;
        return false;
      }
      clearerr(fp);
      return true;
    }
    mem_pos = 0;
    return true;
  }

  size_t ReadSome(pdfium::span<uint8_t> dst) {
    if (dst.empty() || io_error) {
      return 0;
    }
    size_t got = 0;
    if (fp) {
      got = fread(dst.data(), 1, dst.size(), fp);
      if (got == 0 && ferror(fp)) {
        io_error = true;
        return 0;
      }
    } else {
      const size_t avail = mem_size - mem_pos;
      got = std::min(dst.size(), avail);
      if (got > 0) {
        UNSAFE_BUFFERS(std::memcpy(dst.data(), mem + mem_pos, got));
        mem_pos += got;
      }
    }
    if (got > 0 && track_sha) {
      CryptSha256Update(&sha256, dst.first(got));
    }
    return got;
  }

  bool ReadExact(pdfium::span<uint8_t> dst) {
    size_t done = 0;
    while (done < dst.size()) {
      const size_t got = ReadSome(dst.subspan(done));
      if (got == 0) {
        return false;
      }
      done += got;
    }
    return true;
  }

  bool SkipBytes(uint64_t count, DataVector<uint8_t>* scratch) {
    uint64_t remaining = count;
    while (remaining > 0) {
      const size_t step = static_cast<size_t>(
          std::min<uint64_t>(scratch->size(), remaining));
      if (!ReadExact(pdfium::span(*scratch).first(step))) {
        return false;
      }
      remaining -= step;
    }
    return true;
  }

  bool DrainRemainingToSha(std::array<uint8_t, 32>* out_sha256) {
    if (!track_sha) {
      return !io_error;
    }
    DataVector<uint8_t> scratch(kPathExtractChunkBytes);
    while (true) {
      const size_t got = ReadSome(scratch);
      if (got == 0) {
        break;
      }
    }
    if (io_error) {
      return false;
    }
    if (out_sha256) {
      CryptSha256Finish(&sha256, *out_sha256);
    }
    return true;
  }
};

struct PngIhdrInfo {
  uint32_t width = 0;
  uint32_t height = 0;
  uint8_t bit_depth = 0;
  uint8_t color_type = 0;
  uint8_t compression = 0;
  uint8_t filter = 0;
  uint8_t interlace = 0;
};

bool IsValidPngBitDepth(uint8_t color_type, uint8_t bit_depth) {
  switch (color_type) {
    case 0:
      return bit_depth == 1 || bit_depth == 2 || bit_depth == 4 ||
             bit_depth == 8 || bit_depth == 16;
    case 2:
    case 4:
    case 6:
      return bit_depth == 8 || bit_depth == 16;
    case 3:
      return bit_depth == 1 || bit_depth == 2 || bit_depth == 4 ||
             bit_depth == 8;
    default:
      return false;
  }
}

std::optional<PngIhdrInfo> ReadAndValidatePngIhdr(ImageByteSource* src) {
  std::array<uint8_t, 8> sig = {};
  if (!src->ReadExact(sig) ||
      std::memcmp(sig.data(), kPngSignature, sizeof(kPngSignature)) != 0) {
    return std::nullopt;
  }
  std::array<uint8_t, 25> ihdr = {};  // 4 len + 4 type + 13 data + 4 crc
  if (!src->ReadExact(ihdr)) {
    return std::nullopt;
  }
  const uint32_t len = ReadBe32(pdfium::span(ihdr).first(4u));
  if (len != 13 || std::memcmp(ihdr.data() + 4, "IHDR", 4) != 0) {
    return std::nullopt;
  }
  const uint32_t expected_crc =
      fxcodec::ComputeCrc32(0, pdfium::span(ihdr).subspan(4u, 17u));
  const uint32_t stored_crc = ReadBe32(pdfium::span(ihdr).subspan(21u, 4u));
  if (expected_crc != stored_crc) {
    return std::nullopt;
  }
  PngIhdrInfo info;
  info.width = ReadBe32(pdfium::span(ihdr).subspan(8u, 4u));
  info.height = ReadBe32(pdfium::span(ihdr).subspan(12u, 4u));
  info.bit_depth = ihdr[16];
  info.color_type = ihdr[17];
  info.compression = ihdr[18];
  info.filter = ihdr[19];
  info.interlace = ihdr[20];
  if (info.width == 0 || info.height == 0 ||
      info.width > static_cast<uint32_t>(std::numeric_limits<int>::max()) ||
      info.height > static_cast<uint32_t>(std::numeric_limits<int>::max()) ||
      info.compression != 0 || info.filter != 0 ||
      (info.interlace != 0 && info.interlace != 1) ||
      !IsValidPngBitDepth(info.color_type, info.bit_depth)) {
    return std::nullopt;
  }
  return info;
}

std::optional<JpegModule::ImageInfo> LoadJpegInfoFromSource(
    ImageByteSource* src) {
  if (!src->Reset(false)) {
    return std::nullopt;
  }
  std::vector<uint8_t> prefix(65536);
  const size_t got = src->ReadSome(prefix);
  if (got < 4 || prefix[0] != 0xFF || prefix[1] != 0xD8 || prefix[2] != 0xFF) {
    return std::nullopt;
  }
  prefix.resize(got);
  auto info = JpegModule::LoadInfo(prefix);
  if (info.has_value() && info->width > 0 && info->height > 0 &&
      info->width <= static_cast<uint32_t>(std::numeric_limits<int>::max()) &&
      info->height <= static_cast<uint32_t>(std::numeric_limits<int>::max()) &&
      CPDF_Image::IsValidJpegComponent(info->num_components) &&
      CPDF_Image::IsValidJpegBitsPerComponent(info->bits_per_components)) {
    return info;
  }
  if (got < 65536) {
    return std::nullopt;
  }

  // Fallback for JPEGs with large APPn/COM metadata before SOF: extract only
  // essential JPEG header segments (dropping large APPn/COM blocks) in O(1)
  // memory.
  if (!src->Reset(false)) {
    return std::nullopt;
  }
  std::array<uint8_t, 2> soi = {};
  if (!src->ReadExact(soi) || soi[0] != 0xFF || soi[1] != 0xD8) {
    return std::nullopt;
  }
  std::vector<uint8_t> compact;
  compact.reserve(8192);
  compact.push_back(0xFF);
  compact.push_back(0xD8);
  DataVector<uint8_t> scratch(65536);

  for (int guard = 0; guard < 4096; ++guard) {
    uint8_t byte = 0;
    if (!src->ReadExact(pdfium::span_from_ref(byte))) {
      break;
    }
    if (byte != 0xFF) {
      return std::nullopt;
    }
    uint8_t marker = 0xFF;
    while (marker == 0xFF) {
      if (!src->ReadExact(pdfium::span_from_ref(marker))) {
        return std::nullopt;
      }
    }
    if (marker == 0xD9) {
      compact.push_back(0xFF);
      compact.push_back(0xD9);
      break;
    }
    if (marker == 0x00 || marker == 0x01 || marker == 0xD8 ||
        (marker >= 0xD0 && marker <= 0xD7)) {
      if (compact.size() + 2 > kMaxCompactJpegHeaderBytes) {
        return std::nullopt;
      }
      compact.push_back(0xFF);
      compact.push_back(marker);
      continue;
    }
    std::array<uint8_t, 2> len_buf = {};
    if (!src->ReadExact(len_buf)) {
      return std::nullopt;
    }
    const uint16_t seg_len =
        static_cast<uint16_t>((len_buf[0] << 8) | len_buf[1]);
    if (seg_len < 2) {
      return std::nullopt;
    }
    const size_t payload_len = seg_len - 2;
    const bool skippable =
        ((marker >= 0xE0 && marker <= 0xEF && marker != 0xEE) ||
         marker == 0xFE);
    if (skippable) {
      if (!src->SkipBytes(payload_len, &scratch)) {
        return std::nullopt;
      }
      continue;
    }
    if (compact.size() + 4 + payload_len > kMaxCompactJpegHeaderBytes) {
      return std::nullopt;
    }
    const size_t old_size = compact.size();
    compact.resize(old_size + 4 + payload_len);
    compact[old_size] = 0xFF;
    compact[old_size + 1] = marker;
    compact[old_size + 2] = len_buf[0];
    compact[old_size + 3] = len_buf[1];
    if (payload_len > 0 &&
        !src->ReadExact(pdfium::span(compact).subspan(old_size + 4, payload_len))) {
      return std::nullopt;
    }
    if (marker == 0xDA) {  // SOS
      break;
    }
  }

  info = JpegModule::LoadInfo(compact);
  if (info.has_value() && info->width > 0 && info->height > 0 &&
      info->width <= static_cast<uint32_t>(std::numeric_limits<int>::max()) &&
      info->height <= static_cast<uint32_t>(std::numeric_limits<int>::max()) &&
      CPDF_Image::IsValidJpegComponent(info->num_components) &&
      CPDF_Image::IsValidJpegBitsPerComponent(info->bits_per_components)) {
    return info;
  }
  return std::nullopt;
}

RetainPtr<CPDF_Dictionary> BuildJpegImageDict(
    CPDF_Document* doc,
    const JpegModule::ImageInfo& info) {
  auto dict = doc->New<CPDF_Dictionary>();
  dict->SetNewFor<CPDF_Name>("Type", "XObject");
  dict->SetNewFor<CPDF_Name>("Subtype", "Image");
  dict->SetNewFor<CPDF_Number>("Width", static_cast<int>(info.width));
  dict->SetNewFor<CPDF_Number>("Height", static_cast<int>(info.height));
  const char* csname = "DeviceRGB";
  if (info.num_components == 1) {
    csname = "DeviceGray";
  } else if (info.num_components == 4) {
    csname = "DeviceCMYK";
    auto pDecode = dict->SetNewFor<CPDF_Array>("Decode");
    for (int n = 0; n < 4; n++) {
      pDecode->AppendNew<CPDF_Number>(1);
      pDecode->AppendNew<CPDF_Number>(0);
    }
  }
  dict->SetNewFor<CPDF_Name>("ColorSpace", csname);
  dict->SetNewFor<CPDF_Number>("BitsPerComponent", info.bits_per_components);
  dict->SetNewFor<CPDF_Name>("Filter", "DCTDecode");
  if (!info.color_transform) {
    auto pParms = dict->SetNewFor<CPDF_Dictionary>("DecodeParms");
    pParms->SetNewFor<CPDF_Number>("ColorTransform", 0);
  }
  return dict;
}

RetainPtr<CPDF_Stream> AttachTempFileStream(
    CPDF_Document* doc,
    const char* temp_utf8_path,
    RetainPtr<CPDF_Dictionary> dict,
    const std::array<uint8_t, 32>& raw_sha256,
    std::unique_ptr<IFX_SeekableReadStream::PreviewMip> preview_mip,
    int* out_status) {
  RetainPtr<CFX_FileAccessStream> temp_access =
      CFX_FileAccessStream::CreateFromFilename(temp_utf8_path);
  if (!temp_access) {
    UnlinkUtf8File(temp_utf8_path);
    if (out_status) {
      *out_status = kPathStatusIoFailed;
    }
    return nullptr;
  }
  auto backing = pdfium::MakeRetain<SelfDeletingFileStream>(
      std::move(temp_access), ByteString(temp_utf8_path), raw_sha256,
      std::move(preview_mip));
  return doc->NewIndirect<CPDF_Stream>(std::move(backing), std::move(dict));
}

RetainPtr<CPDF_Stream> IngestJpegToTemp(CPDF_Document* doc,
                                        ImageByteSource* src,
                                        const JpegModule::ImageInfo& info,
                                        const char* temp_utf8_path,
                                        bool want_src_sha,
                                        std::array<uint8_t, 32>* out_src_sha,
                                        int* out_status) {
  if (!src->Reset(want_src_sha)) {
    if (out_status) {
      *out_status = kPathStatusIoFailed;
    }
    return nullptr;
  }
  FILE* temp_fp = OpenBinaryFile(temp_utf8_path, "wb");
  if (!temp_fp) {
    if (out_status) {
      *out_status = kPathStatusIoFailed;
    }
    return nullptr;
  }
  setvbuf(temp_fp, nullptr, _IOFBF, kPathIngestChunkBytes);

  DataVector<uint8_t> buf(kPathIngestChunkBytes);
  FastStreamFingerprintSha256 raw_sha;
  uint64_t total_written = 0;
  bool write_failed = false;

  while (true) {
    const size_t got = src->ReadSome(buf);
    if (got > 0) {
      auto slice = pdfium::span(buf).first(got);
      raw_sha.Update(slice);
      if (fwrite(slice.data(), 1, slice.size(), temp_fp) != slice.size()) {
        write_failed = true;
        break;
      }
      total_written += got;
    } else {
      break;
    }
  }
  if (src->io_error) {
    write_failed = true;
  }
  if (!CloseOutputStream(temp_fp)) {
    write_failed = true;
  }
  if (write_failed || total_written == 0) {
    UnlinkUtf8File(temp_utf8_path);
    if (out_status) {
      *out_status = write_failed ? kPathStatusIoFailed : kPathStatusCodecFailed;
    }
    return nullptr;
  }

  if (want_src_sha && out_src_sha) {
    CryptSha256Finish(&src->sha256, *out_src_sha);
  }
  std::array<uint8_t, 32> raw_digest = raw_sha.Finish();

  RetainPtr<CPDF_Dictionary> dict = BuildJpegImageDict(doc, info);
  RetainPtr<CPDF_Stream> stream =
      AttachTempFileStream(doc, temp_utf8_path, std::move(dict), raw_digest,
                           nullptr, out_status);
  if (stream && out_status) {
    *out_status = kPathStatusSuccess;
  }
  return stream;
}

enum class PngFastPathOutcome {
  kSuccess,
  kFallbackToLibpng,
  kFailed,
};

RetainPtr<CPDF_Dictionary> BuildPngRgbOrGrayDict(CPDF_Document* doc,
                                                 uint32_t width,
                                                 uint32_t height,
                                                 int channels) {
  auto dict = doc->New<CPDF_Dictionary>();
  dict->SetNewFor<CPDF_Name>("Type", "XObject");
  dict->SetNewFor<CPDF_Name>("Subtype", "Image");
  dict->SetNewFor<CPDF_Number>("Width", static_cast<int>(width));
  dict->SetNewFor<CPDF_Number>("Height", static_cast<int>(height));
  dict->SetNewFor<CPDF_Name>("ColorSpace",
                             channels == 1 ? "DeviceGray" : "DeviceRGB");
  dict->SetNewFor<CPDF_Number>("BitsPerComponent", 8);
  dict->SetNewFor<CPDF_Name>("Filter", "FlateDecode");
  auto parms = dict->SetNewFor<CPDF_Dictionary>("DecodeParms");
  parms->SetNewFor<CPDF_Number>("Predictor", 15);
  parms->SetNewFor<CPDF_Number>("Colors", channels);
  parms->SetNewFor<CPDF_Number>("BitsPerComponent", 8);
  parms->SetNewFor<CPDF_Number>("Columns", static_cast<int>(width));
  return dict;
}

PngFastPathOutcome TryIngestPngFastPath(
    CPDF_Document* doc,
    ImageByteSource* src,
    const PngIhdrInfo& ihdr,
    const char* temp_utf8_path,
    bool want_src_sha,
    std::array<uint8_t, 32>* out_src_sha,
    RetainPtr<CPDF_Stream>* out_stream,
    int* out_status) {
  if (ihdr.bit_depth != 8 || ihdr.interlace != 0 ||
      (ihdr.color_type != 2 && ihdr.color_type != 0)) {
    return PngFastPathOutcome::kFallbackToLibpng;
  }
  const int channels = (ihdr.color_type == 2) ? 3 : 1;
  const uint64_t row_stride =
      1ULL + static_cast<uint64_t>(ihdr.width) * static_cast<uint64_t>(channels);
  if (ihdr.height >
      std::numeric_limits<uint64_t>::max() / std::max<uint64_t>(1, row_stride)) {
    if (out_status) {
      *out_status = kPathStatusCodecFailed;
    }
    return PngFastPathOutcome::kFailed;
  }
  const uint64_t expected_inflated =
      static_cast<uint64_t>(ihdr.height) * row_stride;

  if (!src->Reset(want_src_sha)) {
    if (out_status) {
      *out_status = kPathStatusIoFailed;
    }
    return PngFastPathOutcome::kFailed;
  }
  if (!ReadAndValidatePngIhdr(src).has_value()) {
    if (out_status) {
      *out_status = kPathStatusCodecFailed;
    }
    return PngFastPathOutcome::kFailed;
  }

  DataVector<uint8_t> chunk_buf(kPathExtractChunkBytes);
  std::array<uint8_t, 8> chunk_hdr = {};
  uint32_t chunk_len = 0;
  std::array<uint8_t, 4> chunk_type = {};

  auto read_chunk_header = [&]() -> bool {
    if (!src->ReadExact(chunk_hdr)) {
      return false;
    }
    chunk_len = ReadBe32(pdfium::span(chunk_hdr).first(4u));
    if (chunk_len > 0x7FFFFFFFU) {
      return false;
    }
    std::memcpy(chunk_type.data(), chunk_hdr.data() + 4, 4);
    return true;
  };

  auto is_type = [&](const char* name) {
    return std::memcmp(chunk_type.data(), name, 4) == 0;
  };

  auto verify_trailing_crc = [&](uint32_t running_crc) -> bool {
    std::array<uint8_t, 4> crc_bytes = {};
    if (!src->ReadExact(crc_bytes)) {
      return false;
    }
    return running_crc == ReadBe32(crc_bytes);
  };

  bool found_idat = false;
  while (read_chunk_header()) {
    if (is_type("tRNS")) {
      return PngFastPathOutcome::kFallbackToLibpng;
    }
    if (is_type("IDAT")) {
      found_idat = true;
      break;
    }
    if (is_type("IEND")) {
      if (out_status) {
        *out_status = kPathStatusCodecFailed;
      }
      return PngFastPathOutcome::kFailed;
    }
    const bool critical = (chunk_type[0] & 0x20) == 0;
    if (critical && !is_type("PLTE")) {
      if (out_status) {
        *out_status = kPathStatusCodecFailed;
      }
      return PngFastPathOutcome::kFailed;
    }
    uint32_t crc = fxcodec::ComputeCrc32(0, chunk_type);
    uint32_t remaining = chunk_len;
    while (remaining > 0) {
      const size_t step =
          std::min<size_t>(chunk_buf.size(), static_cast<size_t>(remaining));
      auto slice = pdfium::span(chunk_buf).first(step);
      if (!src->ReadExact(slice)) {
        if (out_status) {
          *out_status = src->io_error ? kPathStatusIoFailed
                                      : kPathStatusCodecFailed;
        }
        return PngFastPathOutcome::kFailed;
      }
      crc = fxcodec::ComputeCrc32(crc, slice);
      remaining -= static_cast<uint32_t>(step);
    }
    if (!verify_trailing_crc(crc)) {
      if (out_status) {
        *out_status = src->io_error ? kPathStatusIoFailed
                                    : kPathStatusCodecFailed;
      }
      return PngFastPathOutcome::kFailed;
    }
  }

  if (!found_idat) {
    if (out_status) {
      *out_status = src->io_error ? kPathStatusIoFailed
                                  : kPathStatusCodecFailed;
    }
    return PngFastPathOutcome::kFailed;
  }

  FILE* temp_fp = OpenBinaryFile(temp_utf8_path, "wb");
  if (!temp_fp) {
    if (out_status) {
      *out_status = kPathStatusIoFailed;
    }
    return PngFastPathOutcome::kFailed;
  }
  setvbuf(temp_fp, nullptr, _IOFBF, kPathIngestChunkBytes);

  const bool run_full_zlib_validation =
      expected_inflated <= kSkipFullInflateAboveBytes;
  std::unique_ptr<fxcodec::StreamingZlibValidator> validator;
  if (run_full_zlib_validation) {
    validator = std::make_unique<fxcodec::StreamingZlibValidator>();
    if (!validator->IsValid()) {
      fclose(temp_fp);
      UnlinkUtf8File(temp_utf8_path);
      if (out_status) {
        *out_status = kPathStatusCodecFailed;
      }
      return PngFastPathOutcome::kFailed;
    }
  }

  FastStreamFingerprintSha256 raw_sha;
  uint64_t total_idat_bytes = 0;
  uint64_t inflated_bytes = 0;
  std::array<uint8_t, 2> zlib_hdr = {};
  size_t zlib_hdr_len = 0;
  bool io_failed = false;
  bool codec_failed = false;

  auto validate_inflated = [&](pdfium::span<const uint8_t> inflated) -> bool {
    if (inflated_bytes + inflated.size() > expected_inflated) {
      return false;
    }
    size_t pos = 0;
    while (pos < inflated.size()) {
      const uint64_t rem = (inflated_bytes + pos) % row_stride;
      if (rem == 0) {
        if (inflated[pos] > 4) {
          return false;
        }
        pos += static_cast<size_t>(
            std::min<uint64_t>(row_stride, inflated.size() - pos));
      } else {
        pos += static_cast<size_t>(
            std::min<uint64_t>(row_stride - rem, inflated.size() - pos));
      }
    }
    inflated_bytes += inflated.size();
    return true;
  };

  auto stream_idat_chunk = [&]() -> bool {
    uint32_t crc = fxcodec::ComputeCrc32(0, chunk_type);
    uint32_t remaining = chunk_len;
    while (remaining > 0) {
      const size_t step =
          std::min<size_t>(chunk_buf.size(), static_cast<size_t>(remaining));
      auto slice = pdfium::span(chunk_buf).first(step);
      if (!src->ReadExact(slice)) {
        io_failed = src->io_error;
        codec_failed = !io_failed;
        return false;
      }
      crc = fxcodec::ComputeCrc32(crc, slice);
      if (fwrite(slice.data(), 1, slice.size(), temp_fp) != slice.size()) {
        io_failed = true;
        return false;
      }
      raw_sha.Update(slice);
      for (size_t i = 0; i < slice.size() && zlib_hdr_len < 2; ++i) {
        zlib_hdr[zlib_hdr_len++] = slice[i];
        if (zlib_hdr_len == 2) {
          const uint8_t cmf = zlib_hdr[0];
          const uint8_t flg = zlib_hdr[1];
          const uint16_t check =
              (static_cast<uint16_t>(cmf) << 8) | static_cast<uint16_t>(flg);
          if ((cmf & 0x0f) != 8 || (cmf >> 4) > 7 || (flg & 0x20) != 0 ||
              (check % 31) != 0) {
            codec_failed = true;
            return false;
          }
        }
      }
      total_idat_bytes += step;
      if (validator && !validator->FeedChunk(slice, validate_inflated)) {
        codec_failed = true;
        return false;
      }
      remaining -= static_cast<uint32_t>(step);
    }
    if (!verify_trailing_crc(crc)) {
      io_failed = src->io_error;
      codec_failed = !io_failed;
      return false;
    }
    return true;
  };

  // Stream consecutive IDAT chunks, then trailing chunks through IEND.
  if (stream_idat_chunk()) {
    bool idat_open = true;
    bool seen_iend = false;
    while (read_chunk_header()) {
      if (is_type("IDAT")) {
        if (!idat_open || !stream_idat_chunk()) {
          if (!io_failed) {
            codec_failed = true;
          }
          break;
        }
        continue;
      }
      idat_open = false;
      if (is_type("IEND")) {
        if (chunk_len != 0 ||
            !verify_trailing_crc(fxcodec::ComputeCrc32(0, chunk_type))) {
          io_failed = src->io_error;
          codec_failed = !io_failed;
          break;
        }
        seen_iend = true;
        break;
      }
      const bool critical = (chunk_type[0] & 0x20) == 0;
      if (critical) {
        codec_failed = true;
        break;
      }
      uint32_t crc = fxcodec::ComputeCrc32(0, chunk_type);
      uint32_t remaining = chunk_len;
      while (remaining > 0) {
        const size_t step =
            std::min<size_t>(chunk_buf.size(), static_cast<size_t>(remaining));
        auto slice = pdfium::span(chunk_buf).first(step);
        if (!src->ReadExact(slice)) {
          io_failed = src->io_error;
          codec_failed = !io_failed;
          break;
        }
        crc = fxcodec::ComputeCrc32(crc, slice);
        remaining -= static_cast<uint32_t>(step);
      }
      if (io_failed || codec_failed || !verify_trailing_crc(crc)) {
        if (!io_failed) {
          codec_failed = true;
        }
        break;
      }
    }
    if (!seen_iend && !io_failed) {
      codec_failed = true;
    }
  }

  if (!CloseOutputStream(temp_fp)) {
    io_failed = true;
  }
  if (!io_failed && !codec_failed) {
    if (validator) {
      if (!validator->Finish() || inflated_bytes != expected_inflated ||
          total_idat_bytes == 0) {
        codec_failed = true;
      }
    } else if (zlib_hdr_len < 2 || total_idat_bytes < 6) {
      codec_failed = true;
    }
  }
  if (!io_failed && !codec_failed && want_src_sha &&
      !src->DrainRemainingToSha(out_src_sha)) {
    io_failed = true;
  }

  if (io_failed || codec_failed) {
    UnlinkUtf8File(temp_utf8_path);
    if (out_status) {
      *out_status = io_failed ? kPathStatusIoFailed : kPathStatusCodecFailed;
    }
    return PngFastPathOutcome::kFailed;
  }

  std::array<uint8_t, 32> raw_digest = raw_sha.Finish();

  RetainPtr<CPDF_Dictionary> dict =
      BuildPngRgbOrGrayDict(doc, ihdr.width, ihdr.height, channels);
  RetainPtr<CPDF_Stream> stream =
      AttachTempFileStream(doc, temp_utf8_path, std::move(dict), raw_digest,
                           nullptr, out_status);
  if (!stream) {
    return PngFastPathOutcome::kFailed;
  }
  *out_stream = std::move(stream);
  if (out_status) {
    *out_status = kPathStatusSuccess;
  }
  return PngFastPathOutcome::kSuccess;
}

struct LibpngStreamState {
  ImageByteSource* src = nullptr;
  FILE* rgb_fp = nullptr;
  FILE* alpha_fp = nullptr;
  const char* rgb_temp_path = nullptr;
  const char* alpha_temp_path = nullptr;
  fxcodec::StreamingFlateDeflater rgb_deflater{1};
  std::unique_ptr<fxcodec::StreamingFlateDeflater> alpha_deflater;
  FastStreamFingerprintSha256 rgb_sha;
  FastStreamFingerprintSha256 alpha_sha;
  bool io_failed = false;
  bool codec_failed = false;
  uint32_t width = 0;
  uint32_t height = 0;
  bool has_alpha = false;
};

void LibpngReadFromSource(png_structp png_ptr,
                          png_bytep out_bytes,
                          png_size_t byte_count) {
  auto* st = static_cast<LibpngStreamState*>(png_get_io_ptr(png_ptr));
  auto dst = UNSAFE_BUFFERS(pdfium::span<uint8_t>(out_bytes, byte_count));
  if (!st->src->ReadExact(dst)) {
    if (st->src->io_error) {
      st->io_failed = true;
    } else {
      st->codec_failed = true;
    }
    png_error(png_ptr, "PNG stream read error");
  }
}

void EmitFilteredRgbRow(pdfium::span<const uint8_t> rgb_row,
                        uint32_t w,
                        pdfium::span<uint8_t> filtered_row,
                        LibpngStreamState* st) {
  const size_t rgb_size = static_cast<size_t>(w) * 3;
  filtered_row[0] = 1;  // Sub filter
  filtered_row[1] = rgb_row[0];
  filtered_row[2] = rgb_row[1];
  filtered_row[3] = rgb_row[2];
  for (size_t x = 3; x < rgb_size; ++x) {
    filtered_row[1 + x] =
        static_cast<uint8_t>(rgb_row[x] - rgb_row[x - 3]);
  }
  auto sink = [st](pdfium::span<const uint8_t> out) {
    if (out.empty()) {
      return true;
    }
    st->rgb_sha.Update(out);
    if (fwrite(out.data(), 1, out.size(), st->rgb_fp) != out.size()) {
      st->io_failed = true;
      return false;
    }
    return true;
  };
  if (!st->rgb_deflater.DeflateChunk(filtered_row, sink)) {
    if (!st->io_failed) {
      st->codec_failed = true;
    }
  }
}

void EmitAlphaRow(pdfium::span<const uint8_t> alpha_row,
                  LibpngStreamState* st) {
  auto sink = [st](pdfium::span<const uint8_t> out) {
    if (out.empty()) {
      return true;
    }
    st->alpha_sha.Update(out);
    if (fwrite(out.data(), 1, out.size(), st->alpha_fp) != out.size()) {
      st->io_failed = true;
      return false;
    }
    return true;
  };
  if (!st->alpha_deflater->DeflateChunk(alpha_row, sink)) {
    if (!st->io_failed) {
      st->codec_failed = true;
    }
  }
}

// Keep setjmp in a frame with zero C++ objects needing destructors across
// longjmp. All buffers are allocated in outer frames or freed before png_error.
bool RunLibpngDecodeNoUnwind(png_structp png,
                             png_infop info,
                             LibpngStreamState* st,
                             bool* out_is_interlaced,
                             size_t* out_row_bytes,
                             int* out_channels) {
  if (setjmp(png_jmpbuf(png))) {
    return false;
  }
  png_set_read_fn(png, st, LibpngReadFromSource);
  png_read_info(png, info);

  const png_uint_32 w = png_get_image_width(png, info);
  const png_uint_32 h = png_get_image_height(png, info);
  const png_byte color_type = png_get_color_type(png, info);
  const png_byte bit_depth = png_get_bit_depth(png, info);
  const png_byte interlace_type = png_get_interlace_type(png, info);

  if (w == 0 || h == 0 ||
      w > static_cast<png_uint_32>(std::numeric_limits<int>::max()) ||
      h > static_cast<png_uint_32>(std::numeric_limits<int>::max())) {
    st->codec_failed = true;
    return false;
  }

  if (bit_depth == 16) {
    png_set_strip_16(png);
  }
  if (color_type == PNG_COLOR_TYPE_PALETTE) {
    png_set_palette_to_rgb(png);
  }
  if (color_type == PNG_COLOR_TYPE_GRAY && bit_depth < 8) {
    png_set_expand_gray_1_2_4_to_8(png);
  }
  if (png_get_valid(png, info, PNG_INFO_tRNS)) {
    png_set_tRNS_to_alpha(png);
  }
  const bool has_alpha = (color_type & PNG_COLOR_MASK_ALPHA) ||
                         png_get_valid(png, info, PNG_INFO_tRNS);
  if (!(color_type & PNG_COLOR_MASK_COLOR)) {
    png_set_gray_to_rgb(png);
  }
  png_read_update_info(png, info);

  st->width = w;
  st->height = h;
  st->has_alpha = has_alpha;
  *out_is_interlaced = interlace_type != PNG_INTERLACE_NONE;
  *out_row_bytes = png_get_rowbytes(png, info);
  *out_channels = png_get_channels(png, info);
  return true;
}

bool RunLibpngReadRowNoUnwind(png_structp png, png_bytep row_ptr) {
  if (setjmp(png_jmpbuf(png))) {
    return false;
  }
  png_read_row(png, row_ptr, nullptr);
  return true;
}

bool RunLibpngReadImageNoUnwind(png_structp png, png_bytep* rows) {
  if (setjmp(png_jmpbuf(png))) {
    return false;
  }
  png_read_image(png, rows);
  return true;
}

bool RunLibpngReadEndNoUnwind(png_structp png) {
  if (setjmp(png_jmpbuf(png))) {
    return false;
  }
  png_read_end(png, nullptr);
  return true;
}

RetainPtr<CPDF_Stream> IngestPngViaLibpng(CPDF_Document* doc,
                                          ImageByteSource* src,
                                          const char* temp_utf8_path,
                                          const char* smask_temp_utf8_path,
                                          bool want_src_sha,
                                          std::array<uint8_t, 32>* out_src_sha,
                                          int* out_w,
                                          int* out_h,
                                          int* out_status) {
  if (!src->Reset(want_src_sha)) {
    if (out_status) {
      *out_status = kPathStatusIoFailed;
    }
    return nullptr;
  }

  png_structp png =
      png_create_read_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
  if (!png) {
    if (out_status) {
      *out_status = kPathStatusCodecFailed;
    }
    return nullptr;
  }
  png_infop info = png_create_info_struct(png);
  if (!info) {
    png_destroy_read_struct(&png, nullptr, nullptr);
    if (out_status) {
      *out_status = kPathStatusCodecFailed;
    }
    return nullptr;
  }

  LibpngStreamState st;
  st.src = src;
  st.rgb_temp_path = temp_utf8_path;
  st.alpha_temp_path = smask_temp_utf8_path;

  auto cleanup_on_fail = [&](int status) -> RetainPtr<CPDF_Stream> {
    if (st.rgb_fp) {
      fclose(st.rgb_fp);
      st.rgb_fp = nullptr;
    }
    if (st.alpha_fp) {
      fclose(st.alpha_fp);
      st.alpha_fp = nullptr;
    }
    UnlinkUtf8File(temp_utf8_path);
    if (smask_temp_utf8_path && smask_temp_utf8_path[0] != '\0') {
      UnlinkUtf8File(smask_temp_utf8_path);
    }
    if (png) {
      png_destroy_read_struct(&png, &info, nullptr);
    }
    if (out_status) {
      *out_status = status;
    }
    return nullptr;
  };

  if (!st.rgb_deflater.IsValid()) {
    return cleanup_on_fail(kPathStatusCodecFailed);
  }

  bool is_interlaced = false;
  size_t row_bytes = 0;
  int channels = 0;
  if (!RunLibpngDecodeNoUnwind(png, info, &st, &is_interlaced, &row_bytes,
                               &channels)) {
    return cleanup_on_fail(st.io_failed ? kPathStatusIoFailed
                                        : kPathStatusCodecFailed);
  }

  const size_t rgb_size = static_cast<size_t>(st.width) * 3;
  if (row_bytes < rgb_size || (st.has_alpha && channels != 4 && row_bytes < rgb_size)) {
    return cleanup_on_fail(kPathStatusCodecFailed);
  }

  st.rgb_fp = OpenBinaryFile(temp_utf8_path, "wb");
  if (!st.rgb_fp) {
    return cleanup_on_fail(kPathStatusIoFailed);
  }
  setvbuf(st.rgb_fp, nullptr, _IOFBF, kPathIngestChunkBytes);
  const bool emit_smask = st.has_alpha && channels == 4;
  if (emit_smask) {
    if (!smask_temp_utf8_path || smask_temp_utf8_path[0] == '\0') {
      return cleanup_on_fail(kPathStatusIoFailed);
    }
    st.alpha_fp = OpenBinaryFile(smask_temp_utf8_path, "wb");
    if (!st.alpha_fp) {
      return cleanup_on_fail(kPathStatusIoFailed);
    }
    setvbuf(st.alpha_fp, nullptr, _IOFBF, kPathIngestChunkBytes);
    st.alpha_deflater = std::make_unique<fxcodec::StreamingFlateDeflater>(1);
    if (!st.alpha_deflater->IsValid()) {
      return cleanup_on_fail(kPathStatusCodecFailed);
    }
  }

  DataVector<uint8_t> filtered_row(1 + rgb_size);
  DataVector<uint8_t> rgb_scratch(emit_smask ? rgb_size : 0);
  DataVector<uint8_t> alpha_row(emit_smask ? st.width : 0);
  bool any_non_opaque = false;

  const uint64_t decoded_rgb_bytes =
      static_cast<uint64_t>(st.width) * static_cast<uint64_t>(st.height) * 3ULL;
  const uint8_t mip_skip =
      decoded_rgb_bytes >= kPreviewMipThresholdBytes
          ? ComputePreviewMipSkipLevels(st.width, st.height)
          : 0;
  std::unique_ptr<IFX_SeekableReadStream::PreviewMip> rgb_mip;
  std::unique_ptr<IFX_SeekableReadStream::PreviewMip> alpha_mip;
  const uint32_t mip_step = mip_skip > 0 ? (1u << mip_skip) : 1u;
  if (mip_skip > 0) {
    const uint32_t mip_w = st.width >> mip_skip;
    const uint32_t mip_h = st.height >> mip_skip;
    if (mip_w >= 1 && mip_h >= 1) {
      rgb_mip = std::make_unique<IFX_SeekableReadStream::PreviewMip>();
      rgb_mip->width = mip_w;
      rgb_mip->height = mip_h;
      rgb_mip->skip_levels = mip_skip;
      rgb_mip->channels = 3;
      rgb_mip->pixels.resize(static_cast<size_t>(mip_w) * mip_h * 3u);
      if (emit_smask) {
        alpha_mip = std::make_unique<IFX_SeekableReadStream::PreviewMip>();
        alpha_mip->width = mip_w;
        alpha_mip->height = mip_h;
        alpha_mip->skip_levels = mip_skip;
        alpha_mip->channels = 1;
        alpha_mip->pixels.resize(static_cast<size_t>(mip_w) * mip_h);
      }
    }
  }

  auto process_row = [&](uint32_t y, pdfium::span<const uint8_t> src_row) -> bool {
    const uint32_t mip_row = y >> mip_skip;
    const bool sample_mip =
        rgb_mip && (y & (mip_step - 1u)) == 0 && mip_row < rgb_mip->height;
    if (emit_smask) {
      for (uint32_t x = 0; x < st.width; ++x) {
        const size_t s = static_cast<size_t>(x) * 4;
        const size_t d = static_cast<size_t>(x) * 3;
        rgb_scratch[d + 0] = src_row[s + 0];
        rgb_scratch[d + 1] = src_row[s + 1];
        rgb_scratch[d + 2] = src_row[s + 2];
        const uint8_t a = src_row[s + 3];
        if (a != 0xff) {
          any_non_opaque = true;
        }
        alpha_row[x] = a;
      }
      if (sample_mip) {
        uint8_t* rgb_dst =
            rgb_mip->pixels.data() + static_cast<size_t>(mip_row) * rgb_mip->width * 3u;
        uint8_t* a_dst =
            alpha_mip ? (alpha_mip->pixels.data() + static_cast<size_t>(mip_row) * alpha_mip->width)
                      : nullptr;
        for (uint32_t mx = 0; mx < rgb_mip->width; ++mx) {
          const size_t sx = static_cast<size_t>(mx) * mip_step;
          rgb_dst[mx * 3 + 0] = rgb_scratch[sx * 3 + 0];
          rgb_dst[mx * 3 + 1] = rgb_scratch[sx * 3 + 1];
          rgb_dst[mx * 3 + 2] = rgb_scratch[sx * 3 + 2];
          if (a_dst) {
            a_dst[mx] = alpha_row[sx];
          }
        }
      }
      EmitFilteredRgbRow(rgb_scratch, st.width, filtered_row, &st);
      if (!st.io_failed && !st.codec_failed) {
        EmitAlphaRow(alpha_row, &st);
      }
    } else {
      pdfium::span<const uint8_t> rgb_span = src_row.first(rgb_size);
      if (sample_mip) {
        uint8_t* rgb_dst =
            rgb_mip->pixels.data() + static_cast<size_t>(mip_row) * rgb_mip->width * 3u;
        for (uint32_t mx = 0; mx < rgb_mip->width; ++mx) {
          const size_t sx = static_cast<size_t>(mx) * mip_step;
          rgb_dst[mx * 3 + 0] = rgb_span[sx * 3 + 0];
          rgb_dst[mx * 3 + 1] = rgb_span[sx * 3 + 1];
          rgb_dst[mx * 3 + 2] = rgb_span[sx * 3 + 2];
        }
      }
      EmitFilteredRgbRow(rgb_span, st.width, filtered_row, &st);
    }
    return !st.io_failed && !st.codec_failed;
  };

  if (!is_interlaced) {
    DataVector<uint8_t> raw_row(row_bytes);
    for (uint32_t y = 0; y < st.height; ++y) {
      if (!RunLibpngReadRowNoUnwind(png, raw_row.data())) {
        return cleanup_on_fail(st.io_failed ? kPathStatusIoFailed
                                            : kPathStatusCodecFailed);
      }
      if (!process_row(y, raw_row)) {
        return cleanup_on_fail(st.io_failed ? kPathStatusIoFailed
                                            : kPathStatusCodecFailed);
      }
    }
  } else {
    if (row_bytes >
        kMaxInterlacedDecodeBytes / std::max<uint32_t>(1, st.height)) {
      return cleanup_on_fail(kPathStatusCodecFailed);
    }
    DataVector<uint8_t> raw(row_bytes * st.height);
    std::vector<png_bytep> rows(st.height);
    for (uint32_t y = 0; y < st.height; ++y) {
      rows[y] = raw.data() + static_cast<size_t>(y) * row_bytes;
    }
    if (!RunLibpngReadImageNoUnwind(png, rows.data())) {
      return cleanup_on_fail(st.io_failed ? kPathStatusIoFailed
                                          : kPathStatusCodecFailed);
    }
    for (uint32_t y = 0; y < st.height; ++y) {
      if (!process_row(
              y, pdfium::span(raw).subspan(static_cast<size_t>(y) * row_bytes,
                                           row_bytes))) {
        return cleanup_on_fail(st.io_failed ? kPathStatusIoFailed
                                            : kPathStatusCodecFailed);
      }
    }
  }

  if (!RunLibpngReadEndNoUnwind(png)) {
    return cleanup_on_fail(st.io_failed ? kPathStatusIoFailed
                                        : kPathStatusCodecFailed);
  }
  png_destroy_read_struct(&png, &info, nullptr);
  png = nullptr;
  info = nullptr;

  auto finish_rgb = [&st](pdfium::span<const uint8_t> out) {
    if (out.empty()) {
      return true;
    }
    st.rgb_sha.Update(out);
    if (fwrite(out.data(), 1, out.size(), st.rgb_fp) != out.size()) {
      st.io_failed = true;
      return false;
    }
    return true;
  };
  if (!st.rgb_deflater.Finish(finish_rgb)) {
    return cleanup_on_fail(st.io_failed ? kPathStatusIoFailed
                                        : kPathStatusCodecFailed);
  }
  if (!CloseOutputStream(st.rgb_fp)) {
    st.rgb_fp = nullptr;
    return cleanup_on_fail(kPathStatusIoFailed);
  }
  st.rgb_fp = nullptr;

  const bool keep_smask = emit_smask && any_non_opaque;
  if (keep_smask) {
    auto finish_alpha = [&st](pdfium::span<const uint8_t> out) {
      if (out.empty()) {
        return true;
      }
      st.alpha_sha.Update(out);
      if (fwrite(out.data(), 1, out.size(), st.alpha_fp) != out.size()) {
        st.io_failed = true;
        return false;
      }
      return true;
    };
    if (!st.alpha_deflater->Finish(finish_alpha)) {
      return cleanup_on_fail(st.io_failed ? kPathStatusIoFailed
                                          : kPathStatusCodecFailed);
    }
    if (!CloseOutputStream(st.alpha_fp)) {
      st.alpha_fp = nullptr;
      return cleanup_on_fail(kPathStatusIoFailed);
    }
    st.alpha_fp = nullptr;
  } else if (emit_smask) {
    if (st.alpha_fp) {
      fclose(st.alpha_fp);
      st.alpha_fp = nullptr;
    }
    UnlinkUtf8File(smask_temp_utf8_path);
    alpha_mip.reset();
  }

  if (want_src_sha && !src->DrainRemainingToSha(out_src_sha)) {
    return cleanup_on_fail(kPathStatusIoFailed);
  }

  std::array<uint8_t, 32> rgb_digest = st.rgb_sha.Finish();
  RetainPtr<CPDF_Dictionary> dict =
      BuildPngRgbOrGrayDict(doc, st.width, st.height, 3);

  uint32_t smask_objnum = 0;
  if (keep_smask) {
    std::array<uint8_t, 32> alpha_digest = st.alpha_sha.Finish();
    auto mask_dict = doc->New<CPDF_Dictionary>();
    mask_dict->SetNewFor<CPDF_Name>("Type", "XObject");
    mask_dict->SetNewFor<CPDF_Name>("Subtype", "Image");
    mask_dict->SetNewFor<CPDF_Number>("Width", static_cast<int>(st.width));
    mask_dict->SetNewFor<CPDF_Number>("Height", static_cast<int>(st.height));
    mask_dict->SetNewFor<CPDF_Name>("ColorSpace", "DeviceGray");
    mask_dict->SetNewFor<CPDF_Number>("BitsPerComponent", 8);
    mask_dict->SetNewFor<CPDF_Name>("Filter", "FlateDecode");
    RetainPtr<CPDF_Stream> smask_stream = AttachTempFileStream(
        doc, smask_temp_utf8_path, std::move(mask_dict), alpha_digest,
        std::move(alpha_mip), out_status);
    if (!smask_stream) {
      UnlinkUtf8File(temp_utf8_path);
      return nullptr;
    }
    smask_objnum = smask_stream->GetObjNum();
    dict->SetNewFor<CPDF_Reference>("SMask", doc, smask_objnum);
  }

  RetainPtr<CPDF_Stream> img_stream = AttachTempFileStream(
      doc, temp_utf8_path, std::move(dict), rgb_digest, std::move(rgb_mip),
      out_status);
  if (!img_stream) {
    if (smask_objnum != 0) {
      doc->DeleteIndirectObject(smask_objnum);
    }
    return nullptr;
  }

  *out_w = static_cast<int>(st.width);
  *out_h = static_cast<int>(st.height);
  if (out_status) {
    *out_status = kPathStatusSuccess;
  }
  return img_stream;
}

RetainPtr<CPDF_Stream> CreateImageXObjectFromSource(
    CPDF_Document* doc,
    ImageByteSource* src,
    const char* temp_utf8_path,
    const char* smask_temp_utf8_path,
    int* out_width,
    int* out_height,
    char* out_sha256_hex,
    unsigned long sha256_cap,
    int* out_status) {
  if (out_width) {
    *out_width = 0;
  }
  if (out_height) {
    *out_height = 0;
  }
  if (out_status) {
    *out_status = kPathStatusCodecFailed;
  }
  if (!doc || !temp_utf8_path || temp_utf8_path[0] == '\0') {
    if (out_status) {
      *out_status = kPathStatusIoFailed;
    }
    return nullptr;
  }
  if (!src->Reset(false)) {
    if (out_status) {
      *out_status = kPathStatusIoFailed;
    }
    return nullptr;
  }

  std::array<uint8_t, 8> head = {};
  const size_t head_got = src->ReadSome(head);
  if (head_got < 4) {
    if (out_status) {
      *out_status = src->io_error ? kPathStatusIoFailed
                                  : kPathStatusCodecFailed;
    }
    return nullptr;
  }

  const bool want_sha = out_sha256_hex && sha256_cap >= 65;
  std::array<uint8_t, 32> src_sha = {};

  if (head_got >= 8 &&
      std::memcmp(head.data(), kPngSignature, sizeof(kPngSignature)) == 0) {
    if (!src->Reset(false)) {
      if (out_status) {
        *out_status = kPathStatusIoFailed;
      }
      return nullptr;
    }
    std::optional<PngIhdrInfo> ihdr = ReadAndValidatePngIhdr(src);
    if (!ihdr.has_value()) {
      if (out_status) {
        *out_status = src->io_error ? kPathStatusIoFailed
                                    : kPathStatusCodecFailed;
      }
      return nullptr;
    }
    RetainPtr<CPDF_Stream> fast_stream;
    const PngFastPathOutcome fast_outcome = TryIngestPngFastPath(
        doc, src, *ihdr, temp_utf8_path, want_sha, &src_sha, &fast_stream,
        out_status);
    if (fast_outcome == PngFastPathOutcome::kSuccess) {
      if (out_width) {
        *out_width = static_cast<int>(ihdr->width);
      }
      if (out_height) {
        *out_height = static_cast<int>(ihdr->height);
      }
      if (want_sha) {
        WriteSha256Hex(src_sha, out_sha256_hex, sha256_cap);
      }
      return fast_stream;
    }
    if (fast_outcome == PngFastPathOutcome::kFailed) {
      return nullptr;
    }
    int w = 0;
    int h = 0;
    RetainPtr<CPDF_Stream> slow_stream = IngestPngViaLibpng(
        doc, src, temp_utf8_path, smask_temp_utf8_path, want_sha, &src_sha,
        &w, &h, out_status);
    if (slow_stream) {
      if (out_width) {
        *out_width = w;
      }
      if (out_height) {
        *out_height = h;
      }
      if (want_sha) {
        WriteSha256Hex(src_sha, out_sha256_hex, sha256_cap);
      }
    }
    return slow_stream;
  }

  if (head[0] == 0xFF && head[1] == 0xD8 && head[2] == 0xFF) {
    std::optional<JpegModule::ImageInfo> jpeg_info = LoadJpegInfoFromSource(src);
    if (!jpeg_info.has_value()) {
      if (out_status) {
        *out_status = src->io_error ? kPathStatusIoFailed
                                    : kPathStatusCodecFailed;
      }
      return nullptr;
    }
    RetainPtr<CPDF_Stream> jpeg_stream = IngestJpegToTemp(
        doc, src, *jpeg_info, temp_utf8_path, want_sha, &src_sha, out_status);
    if (jpeg_stream) {
      if (out_width) {
        *out_width = static_cast<int>(jpeg_info->width);
      }
      if (out_height) {
        *out_height = static_cast<int>(jpeg_info->height);
      }
      if (want_sha) {
        WriteSha256Hex(src_sha, out_sha256_hex, sha256_cap);
      }
    }
    return jpeg_stream;
  }

  return nullptr;
}

unsigned int BuildImageDrawingFormXObject(CPDF_Document* doc,
                                          RetainPtr<CPDF_Stream> img_stream,
                                          int w,
                                          int h) {
  if (!doc || !img_stream || w <= 0 || h <= 0) {
    return 0;
  }
  const float scale =
      std::min(1.0f, kMaxDrawingSize / static_cast<float>(std::max(w, h)));
  const float draw_w = static_cast<float>(w) * scale;
  const float draw_h = static_cast<float>(h) * scale;

  auto res = pdfium::MakeRetain<CPDF_Dictionary>(doc->GetByteStringPool());
  res->GetOrCreateDictFor("XObject")
      ->SetNewFor<CPDF_Reference>("Im0", doc, img_stream->GetObjNum());

  auto form_dict =
      pdfium::MakeRetain<CPDF_Dictionary>(doc->GetByteStringPool());
  form_dict->SetNewFor<CPDF_Name>("Type", "XObject");
  form_dict->SetNewFor<CPDF_Name>("Subtype", "Form");
  form_dict->SetNewFor<CPDF_Number>("FormType", 1);
  auto bbox = form_dict->SetNewFor<CPDF_Array>("BBox");
  bbox->AppendNew<CPDF_Number>(0.0f);
  bbox->AppendNew<CPDF_Number>(0.0f);
  bbox->AppendNew<CPDF_Number>(draw_w);
  bbox->AppendNew<CPDF_Number>(draw_h);
  auto mat = form_dict->SetNewFor<CPDF_Array>("Matrix");
  mat->AppendNew<CPDF_Number>(1.0f);
  mat->AppendNew<CPDF_Number>(0.0f);
  mat->AppendNew<CPDF_Number>(0.0f);
  mat->AppendNew<CPDF_Number>(1.0f);
  mat->AppendNew<CPDF_Number>(0.0f);
  mat->AppendNew<CPDF_Number>(0.0f);
  form_dict->SetFor("Resources", std::move(res));

  std::ostringstream cs;
  cs.imbue(std::locale::classic());
  cs << "q\n" << draw_w << " 0 0 " << draw_h << " 0 0 cm\n/Im0 Do\nQ\n";
  const std::string cs_str = cs.str();
  DataVector<uint8_t> cs_vec(cs_str.begin(), cs_str.end());
  auto form_stream =
      doc->NewIndirect<CPDF_Stream>(std::move(cs_vec), std::move(form_dict));
  return form_stream ? form_stream->GetObjNum() : 0;
}

void CleanupImageStreamObjects(CPDF_Document* doc,
                               const RetainPtr<CPDF_Stream>& img_stream) {
  if (!doc || !img_stream) {
    return;
  }
  uint32_t smask_objnum = 0;
  if (RetainPtr<const CPDF_Dictionary> dict = img_stream->GetDict()) {
    if (RetainPtr<const CPDF_Object> smask = dict->GetObjectFor("SMask")) {
      if (const CPDF_Reference* ref = smask->AsReference()) {
        smask_objnum = ref->GetRefObjNum();
      }
    }
  }
  if (img_stream->GetObjNum() != 0) {
    doc->DeleteIndirectObject(img_stream->GetObjNum());
  }
  if (smask_objnum != 0) {
    doc->DeleteIndirectObject(smask_objnum);
  }
}

}  // namespace

namespace epdf_baidu {

bool SniffImageFile(const char* image_utf8_path,
                    int* out_mime_code,
                    int* out_width,
                    int* out_height) {
  if (out_mime_code) {
    *out_mime_code = kImageMimeUnsupported;
  }
  if (out_width) {
    *out_width = 0;
  }
  if (out_height) {
    *out_height = 0;
  }
  FILE* fp = OpenBinaryFile(image_utf8_path, "rb");
  if (!fp) {
    return false;
  }
  ImageByteSource src;
  src.fp = fp;
  std::array<uint8_t, 8> head = {};
  const size_t got = src.ReadSome(head);
  bool ok = false;
  if (got >= 8 &&
      std::memcmp(head.data(), kPngSignature, sizeof(kPngSignature)) == 0) {
    if (src.Reset(false)) {
      if (auto ihdr = ReadAndValidatePngIhdr(&src)) {
        if (out_mime_code) {
          *out_mime_code = kImageMimePng;
        }
        if (out_width) {
          *out_width = static_cast<int>(ihdr->width);
        }
        if (out_height) {
          *out_height = static_cast<int>(ihdr->height);
        }
        ok = true;
      }
    }
  } else if (got >= 4 && head[0] == 0xFF && head[1] == 0xD8 &&
             head[2] == 0xFF) {
    if (auto jpeg_info = LoadJpegInfoFromSource(&src)) {
      if (out_mime_code) {
        *out_mime_code = kImageMimeJpeg;
      }
      if (out_width) {
        *out_width = static_cast<int>(jpeg_info->width);
      }
      if (out_height) {
        *out_height = static_cast<int>(jpeg_info->height);
      }
      ok = true;
    }
  }
  fclose(fp);
  return ok;
}

RetainPtr<CPDF_Stream> CreateImageXObjectFromPath(
    CPDF_Document* doc,
    const char* image_utf8_path,
    const char* temp_utf8_path,
    const char* smask_temp_utf8_path,
    int* out_width,
    int* out_height,
    char* out_sha256_hex,
    unsigned long sha256_cap,
    int* out_status) {
  if (out_status) {
    *out_status = kPathStatusIoFailed;
  }
  FILE* src_fp = OpenBinaryFile(image_utf8_path, "rb");
  if (!src_fp) {
    return nullptr;
  }
  setvbuf(src_fp, nullptr, _IOFBF, kPathIngestChunkBytes);
  ImageByteSource src;
  src.fp = src_fp;
  RetainPtr<CPDF_Stream> stream = CreateImageXObjectFromSource(
      doc, &src, temp_utf8_path, smask_temp_utf8_path, out_width, out_height,
      out_sha256_hex, sha256_cap, out_status);
  fclose(src_fp);
  return stream;
}

RetainPtr<CPDF_Stream> CreateImageXObjectFromMemoryToTemp(
    CPDF_Document* doc,
    const uint8_t* image_data,
    unsigned long image_size,
    const char* temp_utf8_path,
    const char* smask_temp_utf8_path,
    int* out_width,
    int* out_height,
    int* out_status) {
  if (!image_data || image_size < 4) {
    if (out_status) {
      *out_status = kPathStatusCodecFailed;
    }
    return nullptr;
  }
  ImageByteSource src;
  src.mem = image_data;
  src.mem_size = static_cast<size_t>(image_size);
  return CreateImageXObjectFromSource(
      doc, &src, temp_utf8_path, smask_temp_utf8_path, out_width, out_height,
      nullptr, 0, out_status);
}

}  // namespace epdf_baidu

FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_ImageSniffPath(FPDF_BYTESTRING image_utf8_path,
                         int* out_mime_code,
                         int* out_width,
                         int* out_height) {
  return epdf_baidu::SniffImageFile(image_utf8_path, out_mime_code, out_width,
                                    out_height);
}

FPDF_EXPORT unsigned int FPDF_CALLCONV
EPDFBaidu_DocImportImageDrawingFromPath(FPDF_DOCUMENT document,
                                        FPDF_BYTESTRING image_utf8_path,
                                        FPDF_BYTESTRING temp_utf8_path,
                                        FPDF_BYTESTRING smask_temp_utf8_path,
                                        int* out_width,
                                        int* out_height,
                                        char* out_sha256_hex,
                                        unsigned long sha256_cap,
                                        int* out_status) {
  if (out_width) {
    *out_width = 0;
  }
  if (out_height) {
    *out_height = 0;
  }
  if (out_status) {
    *out_status = epdf_baidu::kPathStatusIoFailed;
  }
  CPDF_Document* doc = CPDFDocumentFromFPDFDocument(document);
  if (!doc) {
    return 0;
  }
  CPDF_DocumentViewScope view(doc);
  int w = 0;
  int h = 0;
  RetainPtr<CPDF_Stream> img_stream = epdf_baidu::CreateImageXObjectFromPath(
      doc, image_utf8_path, temp_utf8_path, smask_temp_utf8_path, &w, &h,
      out_sha256_hex, sha256_cap, out_status);
  if (!img_stream) {
    return 0;
  }
  const unsigned int objnum =
      BuildImageDrawingFormXObject(doc, img_stream, w, h);
  if (objnum == 0) {
    CleanupImageStreamObjects(doc, img_stream);
    if (out_status) {
      *out_status = epdf_baidu::kPathStatusCodecFailed;
    }
    return 0;
  }
  if (out_width) {
    *out_width = w;
  }
  if (out_height) {
    *out_height = h;
  }
  return objnum;
}

FPDF_EXPORT unsigned int FPDF_CALLCONV
EPDFBaidu_DocImportImageDrawingToTempPath(FPDF_DOCUMENT document,
                                          const uint8_t* image_data,
                                          unsigned long image_size,
                                          FPDF_BYTESTRING temp_utf8_path,
                                          FPDF_BYTESTRING smask_temp_utf8_path,
                                          int* out_width,
                                          int* out_height,
                                          int* out_status) {
  if (out_width) {
    *out_width = 0;
  }
  if (out_height) {
    *out_height = 0;
  }
  if (out_status) {
    *out_status = epdf_baidu::kPathStatusCodecFailed;
  }
  CPDF_Document* doc = CPDFDocumentFromFPDFDocument(document);
  if (!doc) {
    return 0;
  }
  CPDF_DocumentViewScope view(doc);
  int w = 0;
  int h = 0;
  RetainPtr<CPDF_Stream> img_stream =
      epdf_baidu::CreateImageXObjectFromMemoryToTemp(
          doc, image_data, image_size, temp_utf8_path, smask_temp_utf8_path, &w,
          &h, out_status);
  if (!img_stream) {
    return 0;
  }
  const unsigned int objnum =
      BuildImageDrawingFormXObject(doc, img_stream, w, h);
  if (objnum == 0) {
    CleanupImageStreamObjects(doc, img_stream);
    if (out_status) {
      *out_status = epdf_baidu::kPathStatusCodecFailed;
    }
    return 0;
  }
  if (out_width) {
    *out_width = w;
  }
  if (out_height) {
    *out_height = h;
  }
  return objnum;
}
