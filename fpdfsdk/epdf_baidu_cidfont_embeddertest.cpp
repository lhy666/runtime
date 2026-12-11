// Copyright 2026 Baidu Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <string>
#include <vector>

#include "fpdfsdk/epdf_edit_test_util.h"
#include "public/cpp/fpdf_scopers.h"
#include "public/epdf_baidu_edit.h"
#include "public/epdf_baidu_search.h"
#include "public/epdf_text.h"
#include "public/fpdf_edit.h"
#include "public/fpdf_save.h"
#include "public/fpdf_text.h"
#include "public/fpdfview.h"
#include "testing/embedder_test.h"
#include "testing/fx_string_testhelpers.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace {

std::string UnembeddedCidSingleCharPdf(const std::string& content) {
  return MakePdf({
      "<< /Type /Catalog /Pages 2 0 R >>",
      "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
      "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 600 800] /Contents 4 0 R "
      "/Resources << /Font << /F1 5 0 R >> >> >>",
      Stream(content),
      "<< /Type /Font /Subtype /Type0 /BaseFont /STSongStd-Light-Acro-GBK-EUC-H "
      "/Encoding /GBK-EUC-H /DescendantFonts [6 0 R] >>",
      "<< /Type /Font /Subtype /CIDFontType0 /BaseFont /STSongStd-Light-Acro "
      "/CIDSystemInfo << /Registry (Adobe) /Ordering (GB1) /Supplement 2 >> "
      "/DW 1000 /FontDescriptor 7 0 R >>",
      "<< /Type /FontDescriptor /FontName /STSongStd-Light-Acro /Flags 6 "
      "/Ascent 752 /Descent -271 /CapHeight 737 /StemV 58 "
      "/FontBBox [-134 -254 1001 905] >>",
  });
}

class EPDFBaiduUnembeddedCidEmbedderTest : public EmbedderTest {};

}  // namespace

TEST_F(EPDFBaiduUnembeddedCidEmbedderTest,
       SingleCharUnembeddedCIDFontType0KeepsNonEmptyBoundsAndText) {
  const std::string pdf = UnembeddedCidSingleCharPdf(
      "BT /F1 18 Tf 1 0 0 1 86 200 Tm <d0d5> Tj ET");
  ASSERT_TRUE(OpenDocumentFromMemory(pdf));
  ScopedPage page = LoadScopedPage(0);
  ASSERT_TRUE(page);
  ASSERT_EQ(1, FPDFPage_CountObjects(page.get()));

  FPDF_PAGEOBJECT text_obj = FPDFPage_GetObject(page.get(), 0);
  ASSERT_TRUE(text_obj);
  EXPECT_EQ(FPDF_PAGEOBJ_TEXT, FPDFPageObj_GetType(text_obj));

  float left = 0.0f;
  float bottom = 0.0f;
  float right = 0.0f;
  float top = 0.0f;
  ASSERT_TRUE(FPDFPageObj_GetBounds(text_obj, &left, &bottom, &right, &top));
  EXPECT_GT(right - left, 12.0f);
  EXPECT_LE(right - left, 18.5f);
  EXPECT_GT(top - bottom, 15.0f);

  ScopedFPDFTextPage text_page(FPDFText_LoadPage(page.get()));
  ASSERT_TRUE(text_page);
  ASSERT_EQ(1, FPDFText_CountChars(text_page.get()));
  EXPECT_EQ(0x59D3u, FPDFText_GetUnicode(text_page.get(), 0));

  const unsigned long len =
      FPDFTextObj_GetText(text_obj, text_page.get(), nullptr, 0);
  ASSERT_EQ(4u, len);
  std::vector<FPDF_WCHAR> buf(2);
  ASSERT_EQ(4u, FPDFTextObj_GetText(text_obj, text_page.get(), buf.data(),
                                    static_cast<unsigned long>(buf.size() * 2)));
  EXPECT_EQ(L"\x59d3", GetPlatformWString(buf.data()));

  EPDF_PAGE_CHAR_GEOMETRY geo = {};
  ASSERT_EQ(1, EPDFBaidu_TextGetPageGeometry(text_page.get(), 0, 1, &geo));
  EXPECT_EQ(0u, geo.geometry.flags & EPDF_CHARGEO_EMPTY);
  EXPECT_GT(geo.geometry.loose_box.right - geo.geometry.loose_box.left, 17.0f);
  EXPECT_GT(geo.geometry.loose_box.top - geo.geometry.loose_box.bottom, 15.0f);
  EXPECT_GT(geo.geometry.tight_box.right - geo.geometry.tight_box.left, 12.0f);
  EXPECT_GT(geo.geometry.tight_box.top - geo.geometry.tight_box.bottom, 15.0f);
}

TEST_F(EPDFBaiduUnembeddedCidEmbedderTest,
       TrailingStandaloneSpaceObjectRemainsEmptyAndIgnoredByTextPage) {
  const std::string pdf = UnembeddedCidSingleCharPdf(
      "BT /F1 18 Tf 1 0 0 1 86 200 Tm <d0d5> Tj ET\n"
      "BT /F1 18 Tf 1 0 0 1 110 200 Tm <20> Tj ET");
  ASSERT_TRUE(OpenDocumentFromMemory(pdf));
  ScopedPage page = LoadScopedPage(0);
  ASSERT_TRUE(page);
  ASSERT_EQ(2, FPDFPage_CountObjects(page.get()));

  FPDF_PAGEOBJECT space_obj = FPDFPage_GetObject(page.get(), 1);
  ASSERT_TRUE(space_obj);
  float left = 0.0f;
  float bottom = 0.0f;
  float right = 0.0f;
  float top = 0.0f;
  ASSERT_TRUE(FPDFPageObj_GetBounds(space_obj, &left, &bottom, &right, &top));
  EXPECT_NEAR(0.0f, right - left, 1e-4f);

  ScopedFPDFTextPage text_page(FPDFText_LoadPage(page.get()));
  ASSERT_TRUE(text_page);
  ASSERT_EQ(1, FPDFText_CountChars(text_page.get()));
  EXPECT_EQ(0x59D3u, FPDFText_GetUnicode(text_page.get(), 0));
}

TEST_F(EPDFBaiduUnembeddedCidEmbedderTest,
       CanEncodeAndEditSingleCharUnembeddedCIDFontType0AndReopen) {
  const std::string pdf = UnembeddedCidSingleCharPdf(
      "BT /F1 18 Tf 1 0 0 1 86 200 Tm <d0d5> Tj ET");
  ASSERT_TRUE(OpenDocumentFromMemory(pdf));
  {
    ScopedPage page = LoadScopedPage(0);
    ASSERT_TRUE(page);

    FPDF_PAGEOBJECT text_obj = FPDFPage_GetObject(page.get(), 0);
    ASSERT_TRUE(text_obj);
    FPDF_FONT font = FPDFTextObj_GetFont(text_obj);
    ASSERT_TRUE(font);

    ScopedFPDFWideString replacement = GetFPDFWideString(L"\x5f20");
    EXPECT_TRUE(EPDFBaidu_FontCanEncodeText(font, replacement.get()));
    ASSERT_TRUE(FPDFText_SetText(text_obj, replacement.get()));
    ASSERT_TRUE(FPDFPage_GenerateContent(page.get()));

    ClearString();
    ASSERT_TRUE(FPDF_SaveAsCopy(document(), this, 0));
  }

  ScopedSavedDoc saved_doc = OpenScopedSavedDocument();
  ASSERT_TRUE(saved_doc);
  ScopedSavedPage saved_page = LoadScopedSavedPage(0);
  ASSERT_TRUE(saved_page);
  ASSERT_EQ(1, FPDFPage_CountObjects(saved_page.get()));

  FPDF_PAGEOBJECT saved_obj = FPDFPage_GetObject(saved_page.get(), 0);
  ASSERT_TRUE(saved_obj);
  float left = 0.0f;
  float bottom = 0.0f;
  float right = 0.0f;
  float top = 0.0f;
  ASSERT_TRUE(FPDFPageObj_GetBounds(saved_obj, &left, &bottom, &right, &top));
  EXPECT_GT(right - left, 12.0f);
  EXPECT_LE(right - left, 18.5f);
  EXPECT_GT(top - bottom, 15.0f);

  ScopedFPDFTextPage saved_tp(FPDFText_LoadPage(saved_page.get()));
  ASSERT_TRUE(saved_tp);
  ASSERT_EQ(1, FPDFText_CountChars(saved_tp.get()));
  EXPECT_EQ(0x5F20u, FPDFText_GetUnicode(saved_tp.get(), 0));

  std::vector<FPDF_WCHAR> buf(2);
  ASSERT_EQ(4u, FPDFTextObj_GetText(saved_obj, saved_tp.get(), buf.data(),
                                    static_cast<unsigned long>(buf.size() * 2)));
  EXPECT_EQ(L"\x5f20", GetPlatformWString(buf.data()));
}
