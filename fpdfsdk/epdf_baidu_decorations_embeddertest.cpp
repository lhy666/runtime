// Copyright 2026 Baidu Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// EmbedPDF(baidu-page-decorations): covers rotated watermark Form XObject
// BBox/Matrix, upright rendering across page rotations, and post-add rotation.

#include "public/epdf_baidu_decorations.h"

#include <stdint.h>
#include <stdio.h>

#include <array>
#include <string>
#include <vector>

#include "core/fpdfapi/parser/cpdf_array.h"
#include "core/fpdfapi/parser/cpdf_dictionary.h"
#include "core/fpdfapi/parser/cpdf_document.h"
#include "core/fpdfapi/parser/cpdf_stream.h"
#include "core/fxcrt/retain_ptr.h"
#include "fpdfsdk/cpdfsdk_helpers.h"
#include "public/cpp/fpdf_scopers.h"
#include "public/fpdf_edit.h"
#include "public/fpdfview.h"
#include "testing/embedder_test.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace {

// 2x4 RGB PNG: top 2 rows pure red (255,0,0), bottom 2 rows pure blue (0,0,255).
constexpr uint8_t kTopRedBottomBluePng[] = {
    0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00,
    0x0d, 0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00,
    0x00, 0x04, 0x08, 0x02, 0x00, 0x00, 0x00, 0x2b, 0x8d, 0x79, 0x6e,
    0x00, 0x00, 0x00, 0x13, 0x49, 0x44, 0x41, 0x54, 0x78, 0xda, 0x63,
    0xf8, 0xcf, 0xc0, 0x00, 0x44, 0x0c, 0x50, 0x0a, 0xce, 0x00, 0x51,
    0x00, 0x6f, 0xac, 0x07, 0xf9, 0x94, 0x7d, 0x27, 0x06, 0x00, 0x00,
    0x00, 0x00, 0x49, 0x45, 0x4e, 0x44, 0xae, 0x42, 0x60, 0x82};

std::string BuildSinglePagePdf(const std::string& crop_box, int rotate_deg) {
  std::vector<std::string> objects(4);
  objects[1] = "<< /Type /Catalog /Pages 2 0 R >>";
  objects[2] = "<< /Type /Pages /Count 1 /Kids [3 0 R] >>";
  objects[3] = "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 800] /CropBox " +
               crop_box + " /Rotate " + std::to_string(rotate_deg) +
               " /Resources << >> >>";

  std::string pdf = "%PDF-1.4\n";
  std::vector<size_t> offsets(objects.size(), 0);
  for (size_t i = 1; i < objects.size(); ++i) {
    offsets[i] = pdf.size();
    pdf += std::to_string(i) + " 0 obj\n" + objects[i] + "\nendobj\n";
  }
  const size_t xref = pdf.size();
  pdf += "xref\n0 " + std::to_string(objects.size()) +
         "\n0000000000 65535 f \n";
  for (size_t i = 1; i < objects.size(); ++i) {
    char row[32];
    snprintf(row, sizeof(row), "%010zu 00000 n \n", offsets[i]);
    pdf += row;
  }
  pdf += "trailer\n<< /Size " + std::to_string(objects.size()) +
         " /Root 1 0 R >>\nstartxref\n" + std::to_string(xref) + "\n%%EOF\n";
  return pdf;
}

struct QuadrantCounts {
  int top_red = 0;
  int top_blue = 0;
  int bottom_red = 0;
  int bottom_blue = 0;
  int left_red = 0;
  int left_blue = 0;
  int right_red = 0;
  int right_blue = 0;
  int total_ink = 0;
};

QuadrantCounts RenderAndAnalyze(FPDF_DOCUMENT doc, int page_index, int w, int h) {
  QuadrantCounts counts;
  ScopedFPDFPage page(FPDF_LoadPage(doc, page_index));
  EXPECT_TRUE(page);
  if (!page) {
    return counts;
  }
  ScopedFPDFBitmap bitmap(FPDFBitmap_Create(w, h, 0));
  EXPECT_TRUE(bitmap);
  if (!bitmap) {
    return counts;
  }
  FPDFBitmap_FillRect(bitmap.get(), 0, 0, w, h, 0xFFFFFFFF);
  FPDF_RenderPageBitmap(bitmap.get(), page.get(), 0, 0, w, h, 0,
                        FPDF_REVERSE_BYTE_ORDER);
  const uint8_t* buf =
      static_cast<const uint8_t*>(FPDFBitmap_GetBuffer(bitmap.get()));
  const int stride = FPDFBitmap_GetStride(bitmap.get());
  for (int y = 0; y < h; ++y) {
    const uint8_t* row = buf + y * stride;
    for (int x = 0; x < w; ++x) {
      const uint8_t r = row[x * 4 + 0];
      const uint8_t g = row[x * 4 + 1];
      const uint8_t b = row[x * 4 + 2];
      if (r < 245 || g < 245 || b < 245) {
        ++counts.total_ink;
      }
      const bool is_red = r > 180 && g < 80 && b < 80;
      const bool is_blue = b > 180 && g < 80 && r < 80;
      if (y < h / 2) {
        if (is_red) ++counts.top_red;
        if (is_blue) ++counts.top_blue;
      } else {
        if (is_red) ++counts.bottom_red;
        if (is_blue) ++counts.bottom_blue;
      }
      if (x < w / 2) {
        if (is_red) ++counts.left_red;
        if (is_blue) ++counts.left_blue;
      } else {
        if (is_red) ++counts.right_red;
        if (is_blue) ++counts.right_blue;
      }
    }
  }
  return counts;
}

void AssertArrayNear(const CPDF_Array* arr,
                     const std::vector<float>& expected) {
  ASSERT_TRUE(arr);
  ASSERT_EQ(arr->size(), expected.size());
  for (size_t i = 0; i < expected.size(); ++i) {
    EXPECT_NEAR(arr->GetFloatAt(i), expected[i], 0.01f) << "index=" << i;
  }
}

}  // namespace

class EPDFBaiduDecorationsEmbedderTest : public EmbedderTest {};

TEST_F(EPDFBaiduDecorationsEmbedderTest,
       WatermarkFormMatrixAndBBoxAcrossRotationsAndCropOffset) {
  struct Case {
    int rotation;
    std::vector<float> bbox;
    std::vector<float> matrix;
  };
  const std::array<Case, 4> kCases = {{
      {0, {0, 0, 300, 500}, {1, 0, 0, 1, 50, 80}},
      {90, {0, 0, 500, 300}, {0, 1, -1, 0, 350, 80}},
      {180, {0, 0, 300, 500}, {-1, 0, 0, -1, 350, 580}},
      {270, {0, 0, 500, 300}, {0, -1, 1, 0, 50, 580}},
  }};

  for (const auto& tc : kCases) {
    const std::string pdf = BuildSinglePagePdf("[50 80 350 580]", tc.rotation);
    ASSERT_TRUE(OpenDocumentFromMemory(pdf));
    const int page_index = 0;
    const std::string spec =
        std::string("{\"kind\":\"watermark\",\"text\":\"WM\",\"fontFamily\":"
                    "\"Helvetica\",\"fontSize\":24,\"color\":\"#333333\","
                    "\"opacity\":1,\"angle\":0,\"pattern\":\"single\","
                    "\"pageRotation\":") +
        std::to_string(tc.rotation) + "}";
    ASSERT_TRUE(EPDFBaidu_PageSetDecorations(document(), &page_index, 1,
                                             spec.c_str(), nullptr, 0));

    CPDF_Document* pdf_doc = CPDFDocumentFromFPDFDocument(document());
    ASSERT_TRUE(pdf_doc);
    RetainPtr<const CPDF_Dictionary> page_dict = pdf_doc->GetPageDictionary(0);
    ASSERT_TRUE(page_dict);
    RetainPtr<const CPDF_Dictionary> res = page_dict->GetDictFor("Resources");
    ASSERT_TRUE(res);
    RetainPtr<const CPDF_Dictionary> xobjs = res->GetDictFor("XObject");
    ASSERT_TRUE(xobjs);
    RetainPtr<const CPDF_Stream> form = xobjs->GetStreamFor("FmDeco0");
    ASSERT_TRUE(form);
    RetainPtr<const CPDF_Dictionary> form_dict = form->GetDict();
    ASSERT_TRUE(form_dict);

    AssertArrayNear(form_dict->GetArrayFor("BBox").Get(), tc.bbox);
    AssertArrayNear(form_dict->GetArrayFor("Matrix").Get(), tc.matrix);
    CloseDocument();
  }
}

TEST_F(EPDFBaiduDecorationsEmbedderTest,
       ImageAndTileWatermarkStayUprightAcrossPageRotations) {
  for (int rot : {0, 90, 180, 270}) {
    const std::string pdf = BuildSinglePagePdf("[50 80 350 580]", rot);
    ASSERT_TRUE(OpenDocumentFromMemory(pdf));
    const int page_index = 0;
    const std::string spec =
        std::string("{\"kind\":\"watermark\",\"text\":\"\",\"fontFamily\":"
                    "\"Helvetica\",\"fontSize\":24,\"color\":\"#333333\","
                    "\"opacity\":1,\"angle\":0,\"pattern\":\"single\","
                    "\"imageScale\":0.5,\"pageRotation\":") +
        std::to_string(rot) + "}";
    ASSERT_TRUE(EPDFBaidu_PageSetDecorations(
        document(), &page_index, 1, spec.c_str(), kTopRedBottomBluePng,
        sizeof(kTopRedBottomBluePng)));

    const bool swapped = (rot == 90 || rot == 270);
    const int render_w = swapped ? 200 : 120;
    const int render_h = swapped ? 120 : 200;
    const QuadrantCounts counts = RenderAndAnalyze(document(), 0, render_w, render_h);
    EXPECT_GT(counts.top_red, 50) << "rotation=" << rot;
    EXPECT_EQ(counts.top_blue, 0) << "rotation=" << rot;
    EXPECT_GT(counts.bottom_blue, 50) << "rotation=" << rot;
    EXPECT_EQ(counts.bottom_red, 0) << "rotation=" << rot;
    CloseDocument();
  }

  // Tiled horizontal text watermark on /Rotate 90 uses 500x300 visible BBox.
  const std::string pdf90 = BuildSinglePagePdf("[50 80 350 580]", 90);
  ASSERT_TRUE(OpenDocumentFromMemory(pdf90));
  const int page_index = 0;
  const char* tile_spec =
      "{\"kind\":\"watermark\",\"text\":\"WIDE TILE\",\"fontFamily\":"
      "\"Helvetica\",\"fontSize\":20,\"color\":\"#111111\",\"opacity\":1,"
      "\"angle\":0,\"pattern\":\"tile\",\"pageRotation\":90}";
  ASSERT_TRUE(EPDFBaidu_PageSetDecorations(document(), &page_index, 1,
                                           tile_spec, nullptr, 0));
  CPDF_Document* pdf_doc = CPDFDocumentFromFPDFDocument(document());
  RetainPtr<const CPDF_Stream> form = pdf_doc->GetPageDictionary(0)
                                          ->GetDictFor("Resources")
                                          ->GetDictFor("XObject")
                                          ->GetStreamFor("FmDeco0");
  ASSERT_TRUE(form);
  AssertArrayNear(form->GetDict()->GetArrayFor("BBox").Get(),
                  {0, 0, 500, 300});
  const QuadrantCounts tile_counts = RenderAndAnalyze(document(), 0, 250, 150);
  EXPECT_GT(tile_counts.total_ink, 100);
  CloseDocument();
}

TEST_F(EPDFBaiduDecorationsEmbedderTest,
       RotatingPageAfterAddingWatermarkRotatesWatermarkWithPage) {
  const std::string pdf = BuildSinglePagePdf("[50 80 350 580]", 0);
  ASSERT_TRUE(OpenDocumentFromMemory(pdf));
  const int page_index = 0;
  const char* spec =
      "{\"kind\":\"watermark\",\"text\":\"\",\"fontFamily\":\"Helvetica\","
      "\"fontSize\":24,\"color\":\"#333333\",\"opacity\":1,\"angle\":0,"
      "\"pattern\":\"single\",\"imageScale\":0.5,\"pageRotation\":0}";
  ASSERT_TRUE(EPDFBaidu_PageSetDecorations(
      document(), &page_index, 1, spec, kTopRedBottomBluePng,
      sizeof(kTopRedBottomBluePng)));

  {
    ScopedFPDFPage page(FPDF_LoadPage(document(), 0));
    ASSERT_TRUE(page);
    FPDFPage_SetRotation(page.get(), 1);  // 90 deg CW
  }

  const QuadrantCounts counts = RenderAndAnalyze(document(), 0, 200, 120);
  EXPECT_GT(counts.right_red, 50);
  EXPECT_EQ(counts.left_red, 0);
  EXPECT_GT(counts.left_blue, 50);
  EXPECT_EQ(counts.right_blue, 0);
  CloseDocument();
}
