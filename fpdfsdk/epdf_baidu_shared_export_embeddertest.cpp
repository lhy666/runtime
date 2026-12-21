// Copyright 2026 Baidu Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// EmbedPDF(baidu-ppo-shared-export): page copies share their source's
// self-contained stream views; extraction writes them without loading.

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <string>
#include <vector>

#include "core/fpdfapi/parser/cpdf_dictionary.h"
#include "core/fpdfapi/parser/cpdf_document.h"
#include "core/fpdfapi/parser/cpdf_document_view_scope.h"
#include "core/fpdfapi/parser/cpdf_reference.h"
#include "core/fpdfapi/parser/cpdf_stream.h"
#include "core/fxcrt/data_vector.h"
#include "fpdfsdk/cpdfsdk_helpers.h"
#include "public/cpp/fpdf_scopers.h"
#include "public/epdf_baidu_file.h"
#include "public/epdf_baidu_ppo.h"
#include "public/fpdf_doc.h"
#include "public/fpdf_edit.h"
#include "public/fpdf_save.h"
#include "public/fpdfview.h"
#include "testing/embedder_test.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace {

constexpr size_t kImageBytes = 256 * 1024;  // above kLazyFileStreamThreshold

uint8_t PatternByte(size_t i) {
  return static_cast<uint8_t>((i * 131u + 7u) & 0xffu);
}

// Three pages; pages 1 and 3 draw the same large uncompressed image object;
// two first-level bookmarks target pages 1 and 3; /Info has a /Title.
std::string BuildPdf() {
  std::string image(kImageBytes, '\0');
  for (size_t i = 0; i < kImageBytes; ++i) {
    image[i] = static_cast<char>(PatternByte(i));
  }
  const size_t side = 256;  // 8-bit DeviceGray, 256 wide
  std::vector<std::string> objects(12);
  objects[1] = "<< /Type /Catalog /Pages 2 0 R /Outlines 9 0 R >>";
  objects[2] = "<< /Type /Pages /Count 3 /Kids [3 0 R 4 0 R 5 0 R] >>";
  const char* page =
      "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 300] /Resources << "
      "/XObject << /Im0 7 0 R >> >> /Contents 6 0 R >>";
  objects[3] = page;
  objects[4] = "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 300] >>";
  objects[5] = page;
  const std::string content = "q 256 0 0 256 0 0 cm /Im0 Do Q";
  objects[6] = "<< /Length " + std::to_string(content.size()) +
               " >>\nstream\n" + content + "\nendstream";
  objects[7] = "<< /Type /XObject /Subtype /Image /Width " +
               std::to_string(side) + " /Height " +
               std::to_string(kImageBytes / side) +
               " /ColorSpace /DeviceGray /BitsPerComponent 8 /Length " +
               std::to_string(kImageBytes) + " >>\nstream\n" + image +
               "\nendstream";
  objects[8] = "<< /Title (Shared export) >>";
  objects[9] = "<< /Type /Outlines /First 10 0 R /Last 11 0 R /Count 2 >>";
  objects[10] =
      "<< /Title (First) /Parent 9 0 R /Next 11 0 R /Dest [3 0 R /Fit] >>";
  objects[11] =
      "<< /Title (Third) /Parent 9 0 R /Prev 10 0 R /Dest [5 0 R /Fit] >>";

  std::string pdf = "%PDF-1.7\n";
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
         " /Root 1 0 R /Info 8 0 R >>\nstartxref\n" + std::to_string(xref) +
         "\n%%EOF\n";
  return pdf;
}

struct MemoryAccess {
  FPDF_FILEACCESS access;
  std::string bytes;
  int reads = 0;
};

int GetBlock(void* param,
             unsigned long position,
             unsigned char* buffer,
             unsigned long size) {
  auto* self = static_cast<MemoryAccess*>(param);
  if (position + size > self->bytes.size()) {
    return 0;
  }
  memcpy(buffer, self->bytes.data() + position, size);
  ++self->reads;
  return 1;
}

void InitAccess(MemoryAccess* memory, std::string bytes) {
  memory->bytes = std::move(bytes);
  memory->access.m_FileLen = static_cast<unsigned long>(memory->bytes.size());
  memory->access.m_GetBlock = &GetBlock;
  memory->access.m_Param = memory;
}

class StringWriter final : public FPDF_FILEWRITE {
 public:
  StringWriter() {
    version = 1;
    WriteBlock = &StringWriter::Write;
  }
  const std::string& data() const { return data_; }

 private:
  static int Write(FPDF_FILEWRITE* self, const void* data, unsigned long size) {
    static_cast<StringWriter*>(self)->data_.append(
        static_cast<const char*>(data), size);
    return 1;
  }
  std::string data_;
};

// The image stream page |index| of |doc| draws.
RetainPtr<const CPDF_Stream> ImageOf(FPDF_DOCUMENT doc, int index) {
  CPDF_Document* document = CPDFDocumentFromFPDFDocument(doc);
  CPDF_DocumentViewScope view(document);
  RetainPtr<const CPDF_Dictionary> page = document->GetPageDictionary(index);
  if (!page) {
    return nullptr;
  }
  RetainPtr<const CPDF_Dictionary> resources = page->GetDictFor("Resources");
  RetainPtr<const CPDF_Dictionary> xobjects =
      resources ? resources->GetDictFor("XObject") : nullptr;
  return xobjects ? xobjects->GetStreamFor("Im0") : nullptr;
}

uint32_t ImageObjNumOf(FPDF_DOCUMENT doc, int index) {
  CPDF_Document* document = CPDFDocumentFromFPDFDocument(doc);
  CPDF_DocumentViewScope view(document);
  RetainPtr<const CPDF_Dictionary> page = document->GetPageDictionary(index);
  RetainPtr<const CPDF_Dictionary> resources =
      page ? page->GetDictFor("Resources") : nullptr;
  RetainPtr<const CPDF_Dictionary> xobjects =
      resources ? resources->GetDictFor("XObject") : nullptr;
  RetainPtr<const CPDF_Object> ref =
      xobjects ? xobjects->GetObjectFor("Im0") : nullptr;
  return ref && ref->AsReference() ? ref->AsReference()->GetRefObjNum() : 0;
}

bool ImageBytesIntact(const CPDF_Stream* stream) {
  if (!stream || stream->GetRawSize() != kImageBytes) {
    return false;
  }
  DataVector<uint8_t> raw = stream->ReadAllRawData();
  for (size_t i = 0; i < raw.size(); ++i) {
    if (raw[i] != PatternByte(i)) {
      return false;
    }
  }
  return true;
}

class EPDFBaiduSharedExportEmbedderTest : public EmbedderTest {};

}  // namespace

TEST_F(EPDFBaiduSharedExportEmbedderTest, ImportSharesViewsThatOutliveSource) {
  MemoryAccess memory;
  InitAccess(&memory, BuildPdf());
  ScopedFPDFDocument dest(FPDF_CreateNewDocument());
  {
    ScopedFPDFDocument src(
        EPDFBaidu_LoadCustomDocumentRetained(&memory.access, nullptr));
    ASSERT_TRUE(src);
    ASSERT_TRUE(EPDFBaidu_ImportPagesDetached(dest.get(), src.get(), nullptr, 0,
                                              0, nullptr));
  }
  ASSERT_EQ(3, FPDF_GetPageCount(dest.get()));
  RetainPtr<const CPDF_Stream> image = ImageOf(dest.get(), 0);
  ASSERT_TRUE(image);
  // A shared view, not a copy loaded into memory.
  EXPECT_TRUE(image->IsFileBased());
  EXPECT_TRUE(ImageBytesIntact(image.Get()));
  // Pages 1 and 3 keep drawing one image object.
  EXPECT_EQ(ImageObjNumOf(dest.get(), 0), ImageObjNumOf(dest.get(), 2));

  StringWriter saved;
  ASSERT_TRUE(FPDF_SaveAsCopy(dest.get(), &saved, FPDF_NO_INCREMENTAL));
  ScopedFPDFDocument reopened(FPDF_LoadMemDocument64(
      saved.data().data(), saved.data().size(), nullptr));
  ASSERT_TRUE(reopened);
  EXPECT_EQ(3, FPDF_GetPageCount(reopened.get()));
  EXPECT_TRUE(ImageBytesIntact(ImageOf(reopened.get(), 2).Get()));
}

// Pages copied out into a new document (as PagesExtractor does) and saved:
// the copy saves after its source closes, keeps one image object for both
// pages and the outline items that target the copied pages.
std::string ExtractToString(MemoryAccess* memory,
                            const std::vector<int>& pages) {
  ScopedFPDFDocument dest(FPDF_CreateNewDocument());
  {
    ScopedFPDFDocument src(
        EPDFBaidu_LoadCustomDocumentRetained(&memory->access, nullptr));
    if (!src ||
        !EPDFBaidu_ImportPagesDetached(dest.get(), src.get(), pages.data(),
                                       static_cast<unsigned long>(pages.size()), 0,
                                       nullptr)) {
      return {};
    }
  }
  StringWriter written;
  if (!FPDF_SaveAsCopy(dest.get(), &written, FPDF_NO_INCREMENTAL)) {
    return {};
  }
  return written.data();
}

TEST_F(EPDFBaiduSharedExportEmbedderTest, ExtractKeepsPagesAndOutlines) {
  MemoryAccess memory;
  InitAccess(&memory, BuildPdf());
  const std::string both = ExtractToString(&memory, {2, 0});
  ASSERT_FALSE(both.empty());
  ScopedFPDFDocument out(
      FPDF_LoadMemDocument64(both.data(), both.size(), nullptr));
  ASSERT_TRUE(out);
  EXPECT_EQ(2, FPDF_GetPageCount(out.get()));
  EXPECT_TRUE(ImageBytesIntact(ImageOf(out.get(), 0).Get()));
  EXPECT_TRUE(ImageBytesIntact(ImageOf(out.get(), 1).Get()));
  EXPECT_EQ(ImageObjNumOf(out.get(), 0), ImageObjNumOf(out.get(), 1));
  // The image is written as it was, uncompressed, not re-encoded.
  EXPECT_FALSE(ImageOf(out.get(), 0)->HasFilter());
  int bookmarks = 0;
  for (FPDF_BOOKMARK item = FPDFBookmark_GetFirstChild(out.get(), nullptr);
       item; item = FPDFBookmark_GetNextSibling(out.get(), item)) {
    ++bookmarks;
  }
  EXPECT_EQ(2, bookmarks);

  const std::string middle = ExtractToString(&memory, {1});
  ASSERT_FALSE(middle.empty());
  ScopedFPDFDocument single(
      FPDF_LoadMemDocument64(middle.data(), middle.size(), nullptr));
  ASSERT_TRUE(single);
  EXPECT_EQ(1, FPDF_GetPageCount(single.get()));
  EXPECT_FALSE(FPDFBookmark_GetFirstChild(single.get(), nullptr));
}

TEST_F(EPDFBaiduSharedExportEmbedderTest, DuplicatedPageKeepsOneImageObject) {
  MemoryAccess memory;
  InitAccess(&memory, BuildPdf());
  ScopedFPDFDocument doc(
      EPDFBaidu_LoadCustomDocumentRetained(&memory.access, nullptr));
  ASSERT_TRUE(doc);
  const uint32_t original = ImageObjNumOf(doc.get(), 0);
  ASSERT_NE(0u, original);

  // A page copy as the engine makes one: out to a scratch document, back in.
  ScopedFPDFDocument scratch(FPDF_CreateNewDocument());
  const int first = 0;
  ASSERT_TRUE(EPDFBaidu_ImportPagesDetached(scratch.get(), doc.get(), &first, 1,
                                            0, nullptr));
  const int reads_before = memory.reads;
  ASSERT_TRUE(EPDFBaidu_ImportPagesDetached(doc.get(), scratch.get(), nullptr,
                                            0, 3, nullptr));
  ASSERT_EQ(4, FPDF_GetPageCount(doc.get()));
  // The copy draws the original image, matched by its shared view without
  // reading the image bytes.
  EXPECT_EQ(original, ImageObjNumOf(doc.get(), 3));
  EXPECT_LT(memory.reads - reads_before, 4);
}
