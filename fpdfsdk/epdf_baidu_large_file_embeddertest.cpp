// Copyright 2026 Baidu Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// EmbedPDF(baidu-large-file-64bit): verifies 64-bit native large-PDF open,
// layer edit, 10-digit xref (5 GiB), 64-bit /W[0 8 2] and /W[1 8 2] XRef
// streams (10.5 GiB), and EPDFBaidu_SigDigestPathRange.

#include "public/epdf_baidu_file.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <algorithm>
#include <array>
#include <string>
#include <vector>

#include "build/build_config.h"
#include "core/fdrm/fx_crypt_sha.h"
#include "core/fpdfapi/edit/cpdf_creator.h"
#include "core/fpdfapi/parser/cpdf_document.h"
#include "core/fxcrt/cfx_read_only_span_stream.h"
#include "core/fxcrt/data_vector.h"
#include "core/fxcrt/fx_stream.h"
#include "core/fxcrt/retain_ptr.h"
#include "fpdfsdk/cpdfsdk_helpers.h"
#include "public/cpp/fpdf_scopers.h"
#include "public/epdf_digest.h"
#include "public/epdf_layer.h"
#include "public/epdf_save.h"
#include "public/fpdf_annot.h"
#include "public/fpdf_edit.h"
#include "public/fpdfview.h"
#include "testing/embedder_test.h"

#if BUILDFLAG(IS_POSIX)
#include <fcntl.h>
#include <stdlib.h>
#include <unistd.h>
#endif

#if defined(ARCH_CPU_64_BITS) && BUILDFLAG(IS_POSIX)

namespace {

constexpr uint64_t kFiveGiB = 5ULL * 1024ULL * 1024ULL * 1024ULL;
constexpr uint64_t kTenPointFiveGiB =
    10ULL * 1024ULL * 1024ULL * 1024ULL + 512ULL * 1024ULL * 1024ULL;

class ScopedTempDir {
 public:
  ScopedTempDir() {
    std::string tmpl = "/tmp/epdf_large_test_XXXXXX";
    char* dir = mkdtemp(tmpl.data());
    if (dir) {
      path_ = dir;
    }
  }

  ~ScopedTempDir() {
    for (const std::string& file : files_) {
      unlink(file.c_str());
    }
    if (!path_.empty()) {
      rmdir(path_.c_str());
    }
  }

  bool IsValid() const { return !path_.empty(); }

  std::string Child(const std::string& name) {
    std::string full = path_ + "/" + name;
    files_.push_back(full);
    return full;
  }

 private:
  std::string path_;
  std::vector<std::string> files_;
};

bool WriteAllAt(int fd, off_t offset, const void* data, size_t size) {
  const uint8_t* ptr = static_cast<const uint8_t*>(data);
  size_t remaining = size;
  off_t cursor = offset;
  while (remaining > 0) {
    ssize_t n = pwrite(fd, ptr, remaining, cursor);
    if (n <= 0) {
      return false;
    }
    ptr += n;
    cursor += n;
    remaining -= static_cast<size_t>(n);
  }
  return true;
}

std::string ReadWholeFile(const std::string& path) {
  FILE* fp = fopen(path.c_str(), "rb");
  if (!fp) {
    return {};
  }
  fseek(fp, 0, SEEK_END);
  long len = ftell(fp);
  fseek(fp, 0, SEEK_SET);
  if (len <= 0) {
    fclose(fp);
    return {};
  }
  std::string out(static_cast<size_t>(len), '\0');
  size_t read_bytes = fread(out.data(), 1, out.size(), fp);
  fclose(fp);
  out.resize(read_bytes);
  return out;
}

void AppendUint64BE(std::vector<uint8_t>* out, uint64_t v) {
  for (int shift = 56; shift >= 0; shift -= 8) {
    out->push_back(static_cast<uint8_t>((v >> shift) & 0xff));
  }
}

void AppendUint16BE(std::vector<uint8_t>* out, uint16_t v) {
  out->push_back(static_cast<uint8_t>((v >> 8) & 0xff));
  out->push_back(static_cast<uint8_t>(v & 0xff));
}

std::string Format10Digit(uint64_t val) {
  char buf[32];
  snprintf(buf, sizeof(buf), "%010llu", static_cast<unsigned long long>(val));
  return std::string(buf);
}

// Writes a valid sparse PDF with header at offset 0 and objects 1..4 placed
// starting at |tail_offset|, using either traditional 10-digit xref or a
// 64-bit /Type/XRef/W[1 8 2] stream.
bool CreateSparseLargePdf(const std::string& path,
                          uint64_t tail_offset,
                          bool use_xref_stream,
                          uint64_t* out_objects_offset,
                          uint64_t* out_file_size) {
  int fd = open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0644);
  if (fd < 0) {
    return false;
  }

  static constexpr char kHeader[] = "%PDF-1.5\n%\xe2\xe3\xcf\xd3\n";
  if (!WriteAllAt(fd, 0, kHeader, sizeof(kHeader) - 1)) {
    close(fd);
    return false;
  }

  const char* obj1 = "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n";
  const char* obj2 =
      "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n";
  const char* obj3 =
      "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Contents 4 0 R >>\nendobj\n";
  const char* obj4 = "4 0 obj\n<< /Length 0 >>\nstream\n\nendstream\nendobj\n";

  std::string tail;
  const uint64_t off1 = tail_offset;
  tail += obj1;
  const uint64_t off2 = tail_offset + tail.size();
  tail += obj2;
  const uint64_t off3 = tail_offset + tail.size();
  tail += obj3;
  const uint64_t off4 = tail_offset + tail.size();
  tail += obj4;
  const uint64_t xref_offset = tail_offset + tail.size();

  if (!use_xref_stream) {
    tail += "xref\r\n0 5\r\n";
    tail += "0000000000 65535 f\r\n";
    tail += Format10Digit(off1) + " 00000 n\r\n";
    tail += Format10Digit(off2) + " 00000 n\r\n";
    tail += Format10Digit(off3) + " 00000 n\r\n";
    tail += Format10Digit(off4) + " 00000 n\r\n";
    tail += "trailer\r\n<< /Size 5 /Root 1 0 R >>\r\n";
  } else {
    std::vector<uint8_t> stream_bytes;
    // Entry 0: free
    stream_bytes.push_back(0);
    AppendUint64BE(&stream_bytes, 0);
    AppendUint16BE(&stream_bytes, 65535);
    // Entries 1..4
    for (uint64_t off : {off1, off2, off3, off4}) {
      stream_bytes.push_back(1);
      AppendUint64BE(&stream_bytes, off);
      AppendUint16BE(&stream_bytes, 0);
    }
    // Entry 5: XRef stream itself
    stream_bytes.push_back(1);
    AppendUint64BE(&stream_bytes, xref_offset);
    AppendUint16BE(&stream_bytes, 0);

    char dict_buf[256];
    snprintf(dict_buf, sizeof(dict_buf),
             "5 0 obj << /Type /XRef /Size 6 /Root 1 0 R /W [1 8 2] /Index "
             "[0 6] /Length %zu >>stream\r\n",
             stream_bytes.size());
    tail += dict_buf;
    tail.append(reinterpret_cast<const char*>(stream_bytes.data()),
                stream_bytes.size());
    tail += "\r\nendstream\r\nendobj\r\n";
  }

  char startxref_buf[128];
  snprintf(startxref_buf, sizeof(startxref_buf), "startxref\r\n%llu\r\n%%%%EOF\r\n",
           static_cast<unsigned long long>(xref_offset));
  tail += startxref_buf;

  const uint64_t total_size = tail_offset + tail.size();
  const bool ok = WriteAllAt(fd, static_cast<off_t>(tail_offset), tail.data(),
                             tail.size());
  close(fd);
  if (out_objects_offset) {
    *out_objects_offset = tail_offset;
  }
  if (out_file_size) {
    *out_file_size = total_size;
  }
  return ok;
}

// Copies only the header (first 4 KiB) and [tail_offset, tail_end) into |dst|
// preserving the sparse hole so a 5-10 GiB clone completes in < 2 ms.
bool CloneSparseLargePdf(const std::string& src,
                         const std::string& dst,
                         uint64_t tail_offset,
                         uint64_t src_size) {
  int in_fd = open(src.c_str(), O_RDONLY);
  int out_fd = open(dst.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0644);
  if (in_fd < 0 || out_fd < 0) {
    if (in_fd >= 0) close(in_fd);
    if (out_fd >= 0) close(out_fd);
    return false;
  }

  std::array<uint8_t, 64> header_buf = {};
  ssize_t hdr_read = pread(in_fd, header_buf.data(), header_buf.size(), 0);
  bool ok = hdr_read > 0 &&
            WriteAllAt(out_fd, 0, header_buf.data(), static_cast<size_t>(hdr_read));
  if (ok && src_size > tail_offset) {
    const size_t tail_len = static_cast<size_t>(src_size - tail_offset);
    std::vector<uint8_t> tail_buf(tail_len);
    ssize_t tail_read =
        pread(in_fd, tail_buf.data(), tail_len, static_cast<off_t>(tail_offset));
    ok = tail_read == static_cast<ssize_t>(tail_len) &&
         WriteAllAt(out_fd, static_cast<off_t>(tail_offset), tail_buf.data(),
                    tail_len);
  }
  close(in_fd);
  close(out_fd);
  return ok;
}

bool AddSquareAnnotationAndCommit(FPDF_DOCUMENT layer) {
  if (!EPDFLayer_BeginTransaction(layer)) {
    return false;
  }
  ScopedFPDFPage page(FPDF_LoadPage(layer, 0));
  if (!page) {
    EPDFLayer_AbortTransaction(layer);
    return false;
  }
  ScopedFPDFAnnotation annot(FPDFPage_CreateAnnot(page.get(), FPDF_ANNOT_SQUARE));
  if (!annot) {
    EPDFLayer_AbortTransaction(layer);
    return false;
  }
  FS_RECTF rect{72.0f, 144.0f, 200.0f, 260.0f};
  if (!FPDFAnnot_SetRect(annot.get(), &rect) ||
      !FPDFPage_GenerateContent(page.get())) {
    EPDFLayer_AbortTransaction(layer);
    return false;
  }
  annot.reset();
  page.reset();
  return EPDFLayer_CommitTransaction(layer);
}

class StringArchiveWriteStream final : public IFX_RetainableWriteStream {
 public:
  CONSTRUCT_VIA_MAKE_RETAIN;

  bool WriteBlock(pdfium::span<const uint8_t> buffer) override {
    data_.append(reinterpret_cast<const char*>(buffer.data()), buffer.size());
    return true;
  }

  const std::string& data() const { return data_; }

 private:
  StringArchiveWriteStream() = default;
  ~StringArchiveWriteStream() override = default;

  std::string data_;
};

}  // namespace

class EPDFBaiduLargeFileEmbedderTest : public EmbedderTest {};

TEST_F(EPDFBaiduLargeFileEmbedderTest, FiveGiBOpenEditDeltaArtifactDigest) {
  ScopedTempDir tmp;
  ASSERT_TRUE(tmp.IsValid());

  const std::string base_path = tmp.Child("base_5g.pdf");
  const std::string delta_path = tmp.Child("delta_5g.bin");
  const std::string artifact_path = tmp.Child("artifact_5g.lyr");
  const std::string combined_path = tmp.Child("combined_5g.pdf");

  uint64_t obj_offset = 0;
  uint64_t file_size = 0;
  ASSERT_TRUE(CreateSparseLargePdf(base_path, kFiveGiB, /*use_xref_stream=*/false,
                                   &obj_offset, &file_size));
  ASSERT_TRUE(CloneSparseLargePdf(base_path, combined_path, obj_offset, file_size));

  EPDF_BASE_DOCUMENT base =
      EPDFBaidu_LoadBaseDocumentFromPath(base_path.c_str(), nullptr);
  ASSERT_TRUE(base);

  EPDFLayerOpenStatus open_status = EPDFLayerOpenStatus_kOpenFailed;
  ScopedFPDFDocument layer(
      EPDFLayer_OpenLayer(base, nullptr, nullptr, &open_status));
  ASSERT_TRUE(layer);
  EXPECT_EQ(EPDFLayerOpenStatus_kSuccess, open_status);
  EXPECT_EQ(1, FPDF_GetPageCount(layer.get()));

  ASSERT_TRUE(AddSquareAnnotationAndCommit(layer.get()));

  int save_status = -1;
  FPDF_BOOL changed = false;
  ASSERT_TRUE(EPDFBaidu_SaveLayerDeltaToPathEx(
      layer.get(), delta_path.c_str(), /*append=*/false, &save_status, &changed));
  EXPECT_EQ(EPDFLayerSaveStatus_kSuccess, save_status);
  EXPECT_TRUE(changed);

  const std::string delta_bytes = ReadWholeFile(delta_path);
  ASSERT_FALSE(delta_bytes.empty());
  EXPECT_NE(delta_bytes.find("xref\r\n"), std::string::npos);

  // Append delta directly to the cloned 5 GiB base file and reopen from path.
  save_status = -1;
  changed = false;
  ASSERT_TRUE(EPDFBaidu_SaveLayerDeltaToPathEx(
      layer.get(), combined_path.c_str(), /*append=*/true, &save_status,
      &changed));
  EXPECT_EQ(EPDFLayerSaveStatus_kSuccess, save_status);
  EXPECT_TRUE(changed);

  ASSERT_TRUE(EPDFBaidu_SaveLayerArtifactToPathEx(
      layer.get(), artifact_path.c_str(), &save_status, &changed));
  EXPECT_EQ(EPDFLayerSaveStatus_kSuccess, save_status);
  EXPECT_TRUE(changed);

  // Reopen the combined 5 GiB PDF via EPDFBaidu_LoadBaseDocumentFromPath.
  EPDF_BASE_DOCUMENT combined_base =
      EPDFBaidu_LoadBaseDocumentFromPath(combined_path.c_str(), nullptr);
  ASSERT_TRUE(combined_base);
  ScopedFPDFDocument combined_layer(
      EPDFLayer_OpenLayer(combined_base, nullptr, nullptr, &open_status));
  ASSERT_TRUE(combined_layer);
  {
    ScopedFPDFPage page(FPDF_LoadPage(combined_layer.get(), 0));
    ASSERT_TRUE(page);
    EXPECT_EQ(1, FPDFPage_GetAnnotCount(page.get()));
  }
  combined_layer.reset();
  EPDF_ReleaseBaseDocument(combined_base);

  // Reopen via artifact on the original 5 GiB base.
  const std::string artifact_bytes = ReadWholeFile(artifact_path);
  ASSERT_FALSE(artifact_bytes.empty());
  FPDF_FILEACCESS artifact_access = {};
  artifact_access.m_FileLen = artifact_bytes.size();
  artifact_access.m_Param = const_cast<char*>(artifact_bytes.data());
  artifact_access.m_GetBlock = [](void* param, unsigned long pos,
                                  unsigned char* buf, unsigned long size) -> int {
    const char* src = static_cast<const char*>(param);
    memcpy(buf, src + pos, size);
    return 1;
  };
  ScopedFPDFDocument reopened_from_artifact(EPDFLayer_OpenLayerArtifact(
      base, &artifact_access, nullptr, &open_status));
  ASSERT_TRUE(reopened_from_artifact);
  EXPECT_EQ(EPDFLayerOpenStatus_kSuccess, open_status);
  {
    ScopedFPDFPage page(FPDF_LoadPage(reopened_from_artifact.get(), 0));
    ASSERT_TRUE(page);
    EXPECT_EQ(1, FPDFPage_GetAnnotCount(page.get()));
  }
  reopened_from_artifact.reset();

  // Verify 64-bit path range digest across [0, 32) and [obj_offset, 128).
  const uint64_t range[4] = {0, 32, obj_offset, 128};
  std::array<uint8_t, 32> api_digest = {};
  unsigned long digest_len = static_cast<unsigned long>(api_digest.size());
  ASSERT_TRUE(EPDFBaidu_SigDigestPathRange(combined_path.c_str(), range,
                                           EPDF_DIGEST_SHA256, api_digest.data(),
                                           &digest_len));
  EXPECT_EQ(32UL, digest_len);

  std::array<uint8_t, 32> expected_seg1 = {};
  CryptSha2Context ctx;
  CryptSha256Start(&ctx);
  int fd = open(combined_path.c_str(), O_RDONLY);
  ASSERT_GE(fd, 0);
  std::vector<uint8_t> buf(128);
  ASSERT_EQ(32, pread(fd, buf.data(), 32, 0));
  CryptSha256Update(&ctx, pdfium::span(buf).first(32u));
  ASSERT_EQ(128, pread(fd, buf.data(), 128, static_cast<off_t>(obj_offset)));
  CryptSha256Update(&ctx, pdfium::span(buf).first(128u));
  CryptSha256Finish(&ctx, expected_seg1);
  close(fd);
  EXPECT_EQ(expected_seg1, api_digest);

  layer.reset();
  EPDF_ReleaseBaseDocument(base);
}

TEST_F(EPDFBaiduLargeFileEmbedderTest, TenPointFiveGiBXRefStreamAutoSwitch) {
  ScopedTempDir tmp;
  ASSERT_TRUE(tmp.IsValid());

  // Part A: 10.5 GiB base using 64-bit /W[1 8 2] XRef stream -> incremental
  // layer delta also above 9.31 GiB writes /W[0 8 2] -> append & reopen.
  const std::string base_path = tmp.Child("base_10_5g.pdf");
  const std::string delta_path = tmp.Child("delta_10_5g.bin");
  const std::string combined_path = tmp.Child("combined_10_5g.pdf");

  uint64_t obj_offset = 0;
  uint64_t file_size = 0;
  ASSERT_TRUE(CreateSparseLargePdf(base_path, kTenPointFiveGiB,
                                   /*use_xref_stream=*/true, &obj_offset,
                                   &file_size));
  ASSERT_TRUE(CloneSparseLargePdf(base_path, combined_path, obj_offset, file_size));

  EPDF_BASE_DOCUMENT base =
      EPDFBaidu_LoadBaseDocumentFromPath(base_path.c_str(), nullptr);
  ASSERT_TRUE(base);

  EPDFLayerOpenStatus open_status = EPDFLayerOpenStatus_kOpenFailed;
  ScopedFPDFDocument layer(
      EPDFLayer_OpenLayer(base, nullptr, nullptr, &open_status));
  ASSERT_TRUE(layer);
  EXPECT_EQ(EPDFLayerOpenStatus_kSuccess, open_status);

  ASSERT_TRUE(AddSquareAnnotationAndCommit(layer.get()));

  int save_status = -1;
  FPDF_BOOL changed = false;
  ASSERT_TRUE(EPDFBaidu_SaveLayerDeltaToPathEx(
      layer.get(), delta_path.c_str(), /*append=*/false, &save_status, &changed));
  EXPECT_EQ(EPDFLayerSaveStatus_kSuccess, save_status);
  EXPECT_TRUE(changed);

  const std::string delta_bytes = ReadWholeFile(delta_path);
  EXPECT_NE(delta_bytes.find("/Type/XRef/W[0 8 2]"), std::string::npos);
  // Leading newline avoids matching the trailing `startxref\r\n` token.
  EXPECT_EQ(delta_bytes.find("\nxref\r\n"), std::string::npos);

  ASSERT_TRUE(EPDFBaidu_SaveLayerDeltaToPathEx(
      layer.get(), combined_path.c_str(), /*append=*/true, &save_status,
      &changed));
  EXPECT_EQ(EPDFLayerSaveStatus_kSuccess, save_status);

  EPDF_BASE_DOCUMENT combined_base =
      EPDFBaidu_LoadBaseDocumentFromPath(combined_path.c_str(), nullptr);
  ASSERT_TRUE(combined_base);
  ScopedFPDFDocument combined_layer(
      EPDFLayer_OpenLayer(combined_base, nullptr, nullptr, &open_status));
  ASSERT_TRUE(combined_layer);
  {
    ScopedFPDFPage page(FPDF_LoadPage(combined_layer.get(), 0));
    ASSERT_TRUE(page);
    EXPECT_EQ(1, FPDFPage_GetAnnotCount(page.get()));
  }
  combined_layer.reset();
  EPDF_ReleaseBaseDocument(combined_base);
  layer.reset();
  EPDF_ReleaseBaseDocument(base);

  // Part B: non-incremental full save forced > 9.31 GiB emits /Type/XRef/W[1 8 2].
  ScopedFPDFDocument small_doc(FPDF_CreateNewDocument());
  ASSERT_TRUE(small_doc);
  ScopedFPDFPage blank_page(FPDFPage_New(small_doc.get(), 0, 612, 792));
  ASSERT_TRUE(blank_page);
  blank_page.reset();

  auto write_stream = pdfium::MakeRetain<StringArchiveWriteStream>();
  FX_FILESIZE xref_start = 0;
  {
    // FileBufferArchive flushes into |write_stream| when the creator is
    // destroyed, so inspect the bytes only after this scope ends.
    CPDF_Creator creator(CPDFDocumentFromFPDFDocument(small_doc.get()),
                         write_stream);
    creator.SetNotionalStartOffsetForTesting(10000000000LL);
    ASSERT_TRUE(creator.Create(CPDF_Creator::CreateFlags::kNoOriginal, 15));
    xref_start = creator.xref_start();
  }
  EXPECT_GT(xref_start, 9999999999LL);
  EXPECT_NE(write_stream->data().find("/Type/XRef/W[1 8 2]/Index[0 "),
            std::string::npos);
}

#endif  // defined(ARCH_CPU_64_BITS) && BUILDFLAG(IS_POSIX)
