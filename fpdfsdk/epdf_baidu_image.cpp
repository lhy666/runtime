// Copyright 2026 Baidu Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "public/epdf_baidu_image.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "constants/annotation_common.h"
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
#include "core/fxcrt/bytestring.h"
#include "core/fxcrt/cfx_datetime.h"
#include "core/fxcrt/compiler_specific.h"
#include "core/fxcrt/data_vector.h"
#include "core/fxcrt/fx_coordinates.h"
#include "core/fxcrt/retain_ptr.h"
#include "core/fxcrt/span.h"
#include "core/fxge/cfx_renderdevice.h"
#include "core/fxge/dib/cfx_dibitmap.h"
#include "fpdfsdk/cpdfsdk_helpers.h"
#include "fpdfsdk/epdf_baidu_json.h"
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
