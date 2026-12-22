// Copyright 2026 Baidu Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// EmbedPDF(baidu-large-file-64bit): verifies 64-bit native large-PDF open,
// layer edit, 10-digit xref (5 GiB), 64-bit /W[0 8 2] and /W[1 8 2] XRef
// streams (10.5 GiB), and EPDFBaidu_SigDigestPathRange.

#include "public/epdf_baidu_file.h"
#include "public/epdf_baidu_attachment.h"
#include "public/epdf_baidu_decorations.h"
#include "public/epdf_baidu_image.h"
#include "public/epdf_baidu_ppo.h"
#include "public/epdf_baidu_range.h"
#include "public/epdf_baidu_security.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <algorithm>
#include <array>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "build/build_config.h"
#include "core/fdrm/fx_crypt.h"
#include "core/fdrm/fx_crypt_sha.h"
#include "core/fpdfapi/edit/cpdf_creator.h"
#include "core/fpdfapi/parser/cpdf_array.h"
#include "core/fpdfapi/parser/cpdf_document.h"
#include "core/fpdfapi/parser/cpdf_name.h"
#include "core/fpdfapi/parser/cpdf_number.h"
#include "core/fpdfapi/parser/cpdf_reference.h"
#include "core/fpdfapi/parser/cpdf_security_handler.h"
#include "core/fpdfapi/parser/cpdf_stream.h"
#include "core/fpdfapi/parser/cpdf_string.h"
#include "core/fpdfdoc/cpdf_filespec.h"
#include "core/fxcodec/flate/flatemodule.h"
#include "core/fxcrt/cfx_read_only_span_stream.h"
#include "core/fxcrt/data_vector.h"
#include "core/fxcrt/fx_stream.h"
#include "core/fxcrt/retain_ptr.h"
#include "fpdfsdk/cpdfsdk_helpers.h"
#include "public/cpp/fpdf_scopers.h"
#include "public/epdf_annot.h"
#include "public/epdf_attachment.h"
#include "public/epdf_capture.h"
#include "public/epdf_digest.h"
#include "public/epdf_edit.h"
#include "public/epdf_layer.h"
#include "public/epdf_save.h"
#include "public/epdf_signature.h"
#include "public/epdf_view.h"
#include "public/fpdf_annot.h"
#include "public/fpdf_attachment.h"
#include "public/fpdf_edit.h"
#include "public/fpdfview.h"
#include "testing/embedder_test.h"
#include "testing/fx_string_testhelpers.h"
#include "testing/utils/path_service.h"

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

TEST_F(EPDFBaiduLargeFileEmbedderTest, RangeStream5GiBOnDemandAndProber) {
  ScopedTempDir tmp;
  ASSERT_TRUE(tmp.IsValid());

  const std::string source_path = tmp.Child("source_5g.pdf");
  const std::string cache_path = tmp.Child("cache_5g.bin");

  // Realistic 5 GiB 2-page PDF: header + catalog + pages + page 0 at offset 0,
  // a 5 GiB un-fetched payload object in the middle, and page 1 + xref > 5 GiB.
  std::vector<uint64_t> offsets(8, 0);
  uint64_t file_size = 0;
  {
    int wfd = open(source_path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0644);
    ASSERT_GE(wfd, 0);
    std::string head = "%PDF-1.5\n%\xe2\xe3\xcf\xd3\n";
    offsets[1] = head.size();
    head += "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n";
    offsets[2] = head.size();
    head += "2 0 obj\n<< /Type /Pages /Kids [3 0 R 6 0 R] /Count 2 >>\nendobj\n";
    offsets[3] = head.size();
    head +=
        "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] "
        "/Contents 4 0 R >>\nendobj\n";
    offsets[4] = head.size();
    head += "4 0 obj\n<< /Length 0 >>\nstream\n\nendstream\nendobj\n";
    offsets[5] = head.size();
    head += "5 0 obj\n<< /Length ";
    const uint64_t gap_len = kFiveGiB;
    head += std::to_string(gap_len) + " >>\nstream\n";
    ASSERT_TRUE(WriteAllAt(wfd, 0, head.data(), head.size()));

    uint64_t tail_start = head.size() + gap_len;
    std::string tail = "\nendstream\nendobj\n";
    offsets[6] = tail_start + tail.size();
    tail +=
        "6 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] "
        "/Contents 7 0 R >>\nendobj\n";
    offsets[7] = tail_start + tail.size();
    tail += "7 0 obj\n<< /Length 0 >>\nstream\n\nendstream\nendobj\n";
    const uint64_t xref_offset = tail_start + tail.size();
    tail += "xref\r\n0 8\r\n0000000000 65535 f\r\n";
    for (int id = 1; id <= 7; ++id) {
      tail += Format10Digit(offsets[id]) + " 00000 n\r\n";
    }
    tail += "trailer\r\n<< /Size 8 /Root 1 0 R >>\r\nstartxref\r\n";
    tail += std::to_string(xref_offset) + "\r\n%%EOF\r\n";
    ASSERT_TRUE(WriteAllAt(wfd, static_cast<off_t>(tail_start), tail.data(),
                           tail.size()));
    file_size = tail_start + tail.size();
    close(wfd);
  }
  ASSERT_GT(file_size, 0xFFFFFFFFULL);

  int src_fd = open(source_path.c_str(), O_RDONLY);
  ASSERT_GE(src_fd, 0);

  constexpr unsigned int kChunkSize = 65536;
  FPDF_BOOL already_populated = 1;
  void* coordinator = EPDFBaidu_RangeCoordinatorCreate(
      cache_path.c_str(), file_size, kChunkSize, &already_populated);
  ASSERT_TRUE(coordinator);
  EXPECT_FALSE(already_populated);

  void* stream = EPDFBaidu_RangeStreamCreate(coordinator);
  ASSERT_TRUE(stream);

  auto feed_range = [&](uint64_t off, uint64_t len) {
    uint64_t aligned_start = (off / kChunkSize) * kChunkSize;
    uint64_t end = (std::min)(file_size, off + len);
    uint64_t aligned_end =
        (std::min)(file_size, ((end - 1) / kChunkSize + 1) * kChunkSize);
    size_t read_len = static_cast<size_t>(aligned_end - aligned_start);
    std::vector<uint8_t> buf(read_len, 0);
    ssize_t n = pread(src_fd, buf.data(), buf.size(),
                      static_cast<off_t>(aligned_start));
    ASSERT_GT(n, 0);
    ASSERT_TRUE(EPDFBaidu_RangeCoordinatorWriteRange(
        coordinator, aligned_start, buf.data(),
        static_cast<unsigned int>(buf.size())));
  };

  // Seed header + tail so the non-blocking 64-bit prober can advance through
  // need_ranges -> ready without blocking.
  void* prober = EPDFBaidu_RangeProberCreateFromStream(stream, nullptr);
  ASSERT_TRUE(prober);
  feed_range(0, kChunkSize);
  feed_range(file_size - (std::min<uint64_t>)(file_size, kChunkSize), kChunkSize);

  std::string final_status;
  std::string last_json;
  for (int round = 0; round < 16; ++round) {
    unsigned long out_size = 0;
    void* json_buf = EPDFBaidu_RangeProberAdvanceToOwnedBuffer(
        prober, EPDF_BAIDU_RANGE_MODE_OPEN, nullptr, 0, 8, &out_size);
    ASSERT_TRUE(json_buf);
    std::string json(static_cast<const char*>(json_buf), out_size);
    EPDF_FreeBuffer(json_buf);
    last_json = json;

    if (json.find("\"status\":\"ready\"") != std::string::npos) {
      final_status = "ready";
      EXPECT_NE(json.find("\"pageCount\":2"), std::string::npos);
      break;
    }
    EXPECT_NE(json.find("\"status\":\"need_ranges\""), std::string::npos)
        << "round=" << round << " json=" << json;
    bool fed_any = false;
    // Feed requested offsets (naive parse of {"offset":N,"length":M})
    size_t pos = 0;
    while ((pos = json.find("\"offset\":", pos)) != std::string::npos) {
      pos += 9;
      uint64_t off = std::strtoull(json.c_str() + pos, nullptr, 10);
      size_t len_pos = json.find("\"length\":", pos);
      ASSERT_NE(len_pos, std::string::npos);
      uint64_t len = std::strtoull(json.c_str() + len_pos + 9, nullptr, 10);
      feed_range(off, len);
      fed_any = true;
    }
    ASSERT_TRUE(fed_any) << "round=" << round << " empty ranges json=" << json;
  }
  EXPECT_EQ("ready", final_status) << "last_json=" << last_json;
  EPDFBaidu_RangeProberDestroy(prober);

  // Start background waiter/fetcher thread to serve any on-demand misses
  // during base + custom document load.
  uint64_t fetched_bytes = 0;
  std::thread fetcher([&]() {
    uint64_t req_id = 0;
    uint64_t req_off = 0;
    uint64_t req_len = 0;
    while (EPDFBaidu_RangeCoordinatorWaitForRequest(coordinator, &req_id,
                                                  &req_off, &req_len)) {
      std::vector<uint8_t> buf(static_cast<size_t>(req_len), 0);
      ssize_t n =
          pread(src_fd, buf.data(), buf.size(), static_cast<off_t>(req_off));
      if (n > 0) {
        fetched_bytes += static_cast<uint64_t>(buf.size());
        EPDFBaidu_RangeCoordinatorWriteRange(
            coordinator, req_off, buf.data(),
            static_cast<unsigned int>(buf.size()));
      } else {
        EPDFBaidu_RangeCoordinatorFailRequest(
            coordinator, req_id, EPDF_BAIDU_RANGE_ERR_IO, 0);
      }
    }
  });

  ScopedFPDFDocument custom_doc(
      EPDFBaidu_LoadCustomDocumentFromRangeStream(stream, nullptr));
  ASSERT_TRUE(custom_doc);
  EXPECT_EQ(2, FPDF_GetPageCount(custom_doc.get()));
  {
    ScopedFPDFPage page0(FPDF_LoadPage(custom_doc.get(), 0));
    ASSERT_TRUE(page0);
    ScopedFPDFPage page1(FPDF_LoadPage(custom_doc.get(), 1));
    ASSERT_TRUE(page1);
  }
  custom_doc.reset();

  EPDF_BASE_DOCUMENT base =
      EPDFBaidu_LoadBaseDocumentFromRangeStream(stream, nullptr);
  ASSERT_TRUE(base);
  EPDFLayerOpenStatus open_status = EPDFLayerOpenStatus_kOpenFailed;
  ScopedFPDFDocument layer(
      EPDFLayer_OpenLayer(base, nullptr, nullptr, &open_status));
  ASSERT_TRUE(layer);
  EXPECT_EQ(EPDFLayerOpenStatus_kSuccess, open_status);
  EXPECT_EQ(2, FPDF_GetPageCount(layer.get()));
  layer.reset();
  EPDF_ReleaseBaseDocument(base);

  uint64_t cached_chunks = 0;
  uint64_t total_chunks = 0;
  EPDFBaidu_RangeCoordinatorGetCachedStats(coordinator, &cached_chunks,
                                           &total_chunks);
  EXPECT_GT(cached_chunks, 0ULL);
  EXPECT_LT(cached_chunks * kChunkSize, 16ULL * 1024ULL * 1024ULL);
  EXPECT_LT(fetched_bytes, 16ULL * 1024ULL * 1024ULL);

  // Kept-only mode rejects uncached reads without blocking.
  EPDFBaidu_RangeCoordinatorSetKeptOnlyMode(coordinator, 1);
  std::array<uint8_t, 64> tmp_buf{};
  EXPECT_FALSE(EPDFBaidu_RangeCoordinatorReadCached(
      coordinator, kFiveGiB / 2, tmp_buf.data(), tmp_buf.size()));

  EPDFBaidu_RangeCoordinatorAbort(coordinator, EPDF_BAIDU_RANGE_ERR_ABORTED);
  fetcher.join();

  int http_status = 0;
  EXPECT_EQ(EPDF_BAIDU_RANGE_ERR_ABORTED,
            EPDFBaidu_RangeCoordinatorConsumeError(coordinator, &http_status));

  EPDFBaidu_RangeStreamDestroy(stream);
  EPDFBaidu_RangeCoordinatorDestroy(coordinator);
  close(src_fd);
}

TEST_F(EPDFBaiduLargeFileEmbedderTest,
       Attachment64BitLengthsAndAdaptivePassthrough) {
  ScopedTempDir tmp;
  ASSERT_TRUE(tmp.IsValid());

  // 1. Create an incompressible pseudo-random file (~512 KiB) and a
  //    compressible text file (~512 KiB), plus a 2.1 GiB sparse zero file
  //    (compresses to ~2 MiB via Flate so the test runs fast on any disk).
  const std::string rand_path = tmp.Child("rand.bin");
  const std::string comp_path = tmp.Child("comp.txt");
  const std::string sparse_path = tmp.Child("sparse_2g.bin");
  const std::string rand_tmp = tmp.Child("rand.tmp");
  const std::string comp_tmp = tmp.Child("comp.tmp");
  const std::string sparse_tmp = tmp.Child("sparse.tmp");
  const std::string out_pdf = tmp.Child("attachments.pdf");

  {
    FILE* fp = fopen(rand_path.c_str(), "wb");
    ASSERT_TRUE(fp);
    uint32_t seed = 0x12345678u;
    std::vector<uint8_t> buf(512 * 1024);
    for (uint8_t& b : buf) {
      seed = seed * 1664525u + 1013904223u;
      b = static_cast<uint8_t>(seed >> 24);
    }
    ASSERT_EQ(buf.size(), fwrite(buf.data(), 1, buf.size(), fp));
    fclose(fp);
  }
  {
    FILE* fp = fopen(comp_path.c_str(), "wb");
    ASSERT_TRUE(fp);
    std::vector<uint8_t> buf(512 * 1024, 'A');
    ASSERT_EQ(buf.size(), fwrite(buf.data(), 1, buf.size(), fp));
    fclose(fp);
  }
  constexpr uint64_t kTwoPointOneGiB =
      2ULL * 1024ULL * 1024ULL * 1024ULL + 128ULL * 1024ULL * 1024ULL;
  {
    int fd = open(sparse_path.c_str(), O_CREAT | O_RDWR | O_TRUNC, 0644);
    ASSERT_GE(fd, 0);
    ASSERT_EQ(0, ftruncate(fd, static_cast<off_t>(kTwoPointOneGiB)));
    close(fd);
  }

  ScopedFPDFDocument doc(FPDF_CreateNewDocument());
  ASSERT_TRUE(doc);
  ScopedFPDFPage page(FPDFPage_New(doc.get(), 0, 612, 792));
  ASSERT_TRUE(page);
  EXPECT_TRUE(FPDFPage_GenerateContent(page.get()));
  page.reset();

  const std::string base_pdf = tmp.Child("base.pdf");
  int save_status = 0;
  ASSERT_TRUE(EPDFBaidu_SaveAsCopyToPathEx(doc.get(), base_pdf.c_str(),
                                           FPDF_NO_INCREMENTAL, &save_status));
  doc.reset();

  EPDF_BASE_DOCUMENT base =
      EPDFBaidu_LoadBaseDocumentFromPath(base_pdf.c_str(), nullptr);
  ASSERT_TRUE(base);
  EPDFLayerOpenStatus open_status = EPDFLayerOpenStatus_kOpenFailed;
  ScopedFPDFDocument layer(
      EPDFLayer_OpenLayer(base, nullptr, nullptr, &open_status));
  ASSERT_TRUE(layer);
  ASSERT_TRUE(EPDFLayer_BeginTransaction(layer.get()));

  char rand_sha[65] = {};
  char comp_sha[65] = {};
  char sparse_sha[65] = {};
  int st = -1;

  {
    ScopedFPDFWideString name = GetFPDFWideString(L"rand.bin");
    FPDF_ATTACHMENT att = FPDFDoc_AddAttachment(layer.get(), name.get());
    ASSERT_TRUE(att);
    ASSERT_TRUE(EPDFBaidu_AttachmentWriteFromPath(
        layer.get(), att, rand_path.c_str(), rand_tmp.c_str(), rand_sha,
        sizeof(rand_sha), &st));
    EXPECT_EQ(0, st);
    EXPECT_TRUE(EPDFAttachment_SetSubtype(att, "application/octet-stream"));
    EXPECT_EQ(0, access(rand_tmp.c_str(), F_OK));
    // Verify adaptive sampler skipped Flate for incompressible random data.
    CPDF_FileSpec spec(pdfium::WrapRetain(CPDFObjectFromFPDFAttachment(att)));
    RetainPtr<const CPDF_Stream> fstream = spec.GetFileStream();
    ASSERT_TRUE(fstream);
    EXPECT_FALSE(fstream->HasFilter());
    EXPECT_TRUE(fstream->passthrough_unfiltered());
  }
  {
    ScopedFPDFWideString name = GetFPDFWideString(L"comp.txt");
    FPDF_ATTACHMENT att = FPDFDoc_AddAttachment(layer.get(), name.get());
    ASSERT_TRUE(att);
    ASSERT_TRUE(EPDFBaidu_AttachmentWriteFromPath(
        layer.get(), att, comp_path.c_str(), comp_tmp.c_str(), comp_sha,
        sizeof(comp_sha), &st));
    EXPECT_EQ(0, st);
    CPDF_FileSpec spec(pdfium::WrapRetain(CPDFObjectFromFPDFAttachment(att)));
    RetainPtr<const CPDF_Stream> fstream = spec.GetFileStream();
    ASSERT_TRUE(fstream);
    EXPECT_TRUE(fstream->HasFilter());
  }
  {
    ScopedFPDFWideString name = GetFPDFWideString(L"sparse_2g.bin");
    FPDF_ATTACHMENT att = FPDFDoc_AddAttachment(layer.get(), name.get());
    ASSERT_TRUE(att);
    ASSERT_TRUE(EPDFBaidu_AttachmentWriteFromPath(
        layer.get(), att, sparse_path.c_str(), sparse_tmp.c_str(), sparse_sha,
        sizeof(sparse_sha), &st));
    EXPECT_EQ(0, st);
  }
  ASSERT_TRUE(EPDFLayer_CommitTransaction(layer.get()));
  ASSERT_TRUE(EPDFBaidu_SaveAsCopyToPathEx(layer.get(), out_pdf.c_str(),
                                           FPDF_NO_INCREMENTAL, &save_status));

  layer.reset();
  EPDF_ReleaseBaseDocument(base);

  // SelfDeletingFileStream must have deleted all temporary backing files.
  EXPECT_NE(0, access(rand_tmp.c_str(), F_OK));
  EXPECT_NE(0, access(comp_tmp.c_str(), F_OK));
  EXPECT_NE(0, access(sparse_tmp.c_str(), F_OK));

  // Reopen saved PDF and verify 64-bit metadata, extraction & SHA-256.
  EPDF_BASE_DOCUMENT reopened_base =
      EPDFBaidu_LoadBaseDocumentFromPath(out_pdf.c_str(), nullptr);
  ASSERT_TRUE(reopened_base);
  ScopedFPDFDocument reopened(
      EPDFLayer_OpenLayer(reopened_base, nullptr, nullptr, &open_status));
  ASSERT_TRUE(reopened);
  EXPECT_EQ(3, FPDFDoc_GetAttachmentCount(reopened.get()));

  // Check rand.bin stayed unfiltered in the saved PDF too.
  {
    int idx = EPDFDoc_GetAttachmentIndexByKey(
        reopened.get(), GetFPDFWideString(L"rand.bin").get());
    ASSERT_GE(idx, 0);
    FPDF_ATTACHMENT att = FPDFDoc_GetAttachment(reopened.get(), idx);
    ASSERT_TRUE(att);
    uint64_t sz = 0;
    EXPECT_TRUE(EPDFBaidu_AttachmentGetSize64(att, &sz));
    EXPECT_EQ(512ULL * 1024ULL, sz);
    const std::string ext_path = tmp.Child("rand_out.bin");
    uint64_t out_sz = 0;
    char ext_sha[65] = {};
    ASSERT_TRUE(EPDFBaidu_AttachmentExtractToPath64(
        att, ext_path.c_str(), 0, &out_sz, ext_sha, sizeof(ext_sha), &st));
    EXPECT_EQ(512ULL * 1024ULL, out_sz);
    EXPECT_STREQ(rand_sha, ext_sha);
    EXPECT_EQ(ReadWholeFile(rand_path), ReadWholeFile(ext_path));
    CPDF_FileSpec spec(pdfium::WrapRetain(CPDFObjectFromFPDFAttachment(att)));
    RetainPtr<const CPDF_Stream> fstream = spec.GetFileStream();
    ASSERT_TRUE(fstream);
    EXPECT_FALSE(fstream->HasFilter());
    EXPECT_TRUE(fstream->IsFileBased());
  }

  // Check sparse_2g.bin 64-bit >2 GiB size & digest without OOM/truncation.
  {
    int idx = EPDFDoc_GetAttachmentIndexByKey(
        reopened.get(), GetFPDFWideString(L"sparse_2g.bin").get());
    ASSERT_GE(idx, 0);
    FPDF_ATTACHMENT att = FPDFDoc_GetAttachment(reopened.get(), idx);
    ASSERT_TRUE(att);
    uint64_t sz = 0;
    EXPECT_TRUE(EPDFBaidu_AttachmentGetSize64(att, &sz));
    EXPECT_EQ(kTwoPointOneGiB, sz);
    char digest_sha[65] = {};
    ASSERT_TRUE(EPDFBaidu_AttachmentDigestSha256(att, 0, digest_sha,
                                                 sizeof(digest_sha), &st));
    EXPECT_EQ(0, st);
    EXPECT_STREQ(sparse_sha, digest_sha);
  }

  reopened.reset();
  EPDF_ReleaseBaseDocument(reopened_base);
}

TEST_F(EPDFBaiduLargeFileEmbedderTest,
       AttachmentMetadataPeekReadsZeroStreamBodyBytes) {
  ScopedTempDir tmp;
  ASSERT_TRUE(tmp.IsValid());

  const std::string src_path = tmp.Child("payload_2m.bin");
  const std::string tmp_path = tmp.Child("payload_2m.tmp");
  const std::string pdf_path = tmp.Child("peek_test.pdf");
  {
    FILE* fp = fopen(src_path.c_str(), "wb");
    ASSERT_TRUE(fp);
    uint32_t seed = 0xCAFEBABEu;
    std::vector<uint8_t> buf(2 * 1024 * 1024);
    for (uint8_t& b : buf) {
      seed = seed * 1664525u + 1013904223u;
      b = static_cast<uint8_t>(seed >> 24);
    }
    ASSERT_EQ(buf.size(), fwrite(buf.data(), 1, buf.size(), fp));
    fclose(fp);
  }

  ScopedFPDFDocument doc(FPDF_CreateNewDocument());
  ASSERT_TRUE(doc);
  ScopedFPDFPage page(FPDFPage_New(doc.get(), 0, 612, 792));
  ASSERT_TRUE(page);
  EXPECT_TRUE(FPDFPage_GenerateContent(page.get()));
  page.reset();

  ScopedFPDFWideString name = GetFPDFWideString(L"payload_2m.bin");
  FPDF_ATTACHMENT att = FPDFDoc_AddAttachment(doc.get(), name.get());
  ASSERT_TRUE(att);
  int st = -1;
  char sha[65] = {};
  ASSERT_TRUE(EPDFBaidu_AttachmentWriteFromPath(
      doc.get(), att, src_path.c_str(), tmp_path.c_str(), sha, sizeof(sha),
      &st));
  ASSERT_TRUE(EPDFAttachment_SetSubtype(att, "application/octet-stream"));
  int save_status = 0;
  ASSERT_TRUE(EPDFBaidu_SaveAsCopyToPathEx(doc.get(), pdf_path.c_str(),
                                           FPDF_NO_INCREMENTAL, &save_status));
  doc.reset();

  // Open via RangeCoordinator + RangeStream where only sparse ranges are fed
  // on demand, and count bytes fetched while listing attachment metadata.
  const std::string pdf_bytes = ReadWholeFile(pdf_path);
  const std::string cache_path = tmp.Child("peek_cache.bin");
  ASSERT_GT(pdf_bytes.size(), 2ULL * 1024ULL * 1024ULL);
  constexpr uint32_t kChunkSize = 16 * 1024;
  FPDF_BOOL already_populated = false;
  void* coordinator = EPDFBaidu_RangeCoordinatorCreate(
      cache_path.c_str(), pdf_bytes.size(), kChunkSize, &already_populated);
  ASSERT_TRUE(coordinator);
  EXPECT_FALSE(already_populated);
  void* stream = EPDFBaidu_RangeStreamCreate(coordinator);
  ASSERT_TRUE(stream);

  uint64_t fetched_bytes = 0;
  std::thread fetcher([&]() {
    uint64_t req_id = 0;
    uint64_t req_off = 0;
    uint64_t req_len = 0;
    while (EPDFBaidu_RangeCoordinatorWaitForRequest(coordinator, &req_id,
                                                  &req_off, &req_len)) {
      const size_t avail = req_off < pdf_bytes.size()
                               ? static_cast<size_t>((std::min<uint64_t>)(
                                     req_len, pdf_bytes.size() - req_off))
                               : 0;
      if (avail > 0) {
        fetched_bytes += avail;
        EPDFBaidu_RangeCoordinatorWriteRange(coordinator, req_off,
                                             pdf_bytes.data() + req_off,
                                             static_cast<unsigned int>(avail));
      } else {
        EPDFBaidu_RangeCoordinatorFailRequest(coordinator, req_id,
                                              EPDF_BAIDU_RANGE_ERR_IO, 0);
      }
    }
  });

  EPDF_BASE_DOCUMENT base =
      EPDFBaidu_LoadBaseDocumentFromRangeStream(stream, nullptr);
  ASSERT_TRUE(base);
  EPDFLayerOpenStatus open_status = EPDFLayerOpenStatus_kOpenFailed;
  ScopedFPDFDocument layer(
      EPDFLayer_OpenLayer(base, nullptr, nullptr, &open_status));
  ASSERT_TRUE(layer);

  EXPECT_EQ(1, FPDFDoc_GetAttachmentCount(layer.get()));
  FPDF_ATTACHMENT opened_att = FPDFDoc_GetAttachment(layer.get(), 0);
  ASSERT_TRUE(opened_att);
  unsigned long sub_len = FPDFAttachment_GetSubtype(opened_att, nullptr, 0);
  EXPECT_GT(sub_len, 2u);
  uint64_t sz = 0;
  EXPECT_TRUE(EPDFBaidu_AttachmentGetSize64(opened_att, &sz));
  EXPECT_EQ(2ULL * 1024ULL * 1024ULL, sz);
  EXPECT_TRUE(FPDFAttachment_HasKey(opened_att, "CheckSum"));

  // Listing metadata must NOT fetch the 2 MiB attachment body.
  EXPECT_LT(fetched_bytes, 256ULL * 1024ULL);

  layer.reset();
  EPDF_ReleaseBaseDocument(base);
  EPDFBaidu_RangeCoordinatorAbort(coordinator, EPDF_BAIDU_RANGE_ERR_ABORTED);
  fetcher.join();
  EPDFBaidu_RangeStreamDestroy(stream);
  EPDFBaidu_RangeCoordinatorDestroy(coordinator);
}

TEST_F(EPDFBaiduLargeFileEmbedderTest, AttachmentEncryptedStreamingRoundTrip) {
  ScopedTempDir tmp;
  ASSERT_TRUE(tmp.IsValid());

  const std::string src_path = tmp.Child("secret_src.bin");
  const std::string base_pdf = tmp.Child("enc_base.pdf");
  {
    FILE* fp = fopen(src_path.c_str(), "wb");
    ASSERT_TRUE(fp);
    // 256 KiB + 7 bytes (non-16-byte-multiple exercises AES PKCS#7 tail)
    uint32_t seed = 0xDEADBEEFu;
    std::vector<uint8_t> buf(256 * 1024 + 7);
    for (uint8_t& b : buf) {
      seed = seed * 1664525u + 1013904223u;
      b = static_cast<uint8_t>(seed >> 24);
    }
    ASSERT_EQ(buf.size(), fwrite(buf.data(), 1, buf.size(), fp));
    fclose(fp);
  }
  {
    ScopedFPDFDocument doc(FPDF_CreateNewDocument());
    ASSERT_TRUE(doc);
    ScopedFPDFPage page(FPDFPage_New(doc.get(), 0, 612, 792));
    ASSERT_TRUE(page);
    EXPECT_TRUE(FPDFPage_GenerateContent(page.get()));
    page.reset();
    int save_status = 0;
    ASSERT_TRUE(EPDFBaidu_SaveAsCopyToPathEx(doc.get(), base_pdf.c_str(),
                                             FPDF_NO_INCREMENTAL, &save_status));
  }

  for (int mode : {3, 4, 6}) {  // 3 = RC4-128, 4 = AES-128, 6 = AES-256
    SCOPED_TRACE(mode);
    const std::string enc_pdf =
        tmp.Child("enc_" + std::to_string(mode) + ".pdf");
    const std::string att_tmp =
        tmp.Child("enc_" + std::to_string(mode) + ".tmp");
    const std::string ext_path =
        tmp.Child("enc_" + std::to_string(mode) + "_out.bin");

    EPDF_BASE_DOCUMENT base =
        EPDFBaidu_LoadBaseDocumentFromPath(base_pdf.c_str(), nullptr);
    ASSERT_TRUE(base);
    EPDFLayerOpenStatus open_status = EPDFLayerOpenStatus_kOpenFailed;
    ScopedFPDFDocument layer(
        EPDFLayer_OpenLayer(base, nullptr, nullptr, &open_status));
    ASSERT_TRUE(layer);
    ASSERT_TRUE(EPDFLayer_BeginTransaction(layer.get()));

    ScopedFPDFWideString name = GetFPDFWideString(L"secret.bin");
    FPDF_ATTACHMENT att = FPDFDoc_AddAttachment(layer.get(), name.get());
    ASSERT_TRUE(att);
    char src_sha[65] = {};
    int st = -1;
    ASSERT_TRUE(EPDFBaidu_AttachmentWriteFromPath(
        layer.get(), att, src_path.c_str(), att_tmp.c_str(), src_sha,
        sizeof(src_sha), &st));
    ASSERT_TRUE(EPDFAttachment_SetSubtype(att, "application/x-secret"));
    if (mode == 3) {
      CPDF_Document* raw_doc = CPDFDocumentFromFPDFDocument(layer.get());
      ASSERT_TRUE(raw_doc);
      auto enc_dict = raw_doc->New<CPDF_Dictionary>();
      enc_dict->SetNewFor<CPDF_Name>("Filter", "Standard");
      enc_dict->SetNewFor<CPDF_Number>("V", 2);
      enc_dict->SetNewFor<CPDF_Number>("R", 3);
      enc_dict->SetNewFor<CPDF_Number>("Length", 128);
      enc_dict->SetNewFor<CPDF_Number>("P", static_cast<int32_t>(0xFFFFF0C0u));
      static constexpr std::array<uint8_t, 32> kPad = {
          0x28, 0xbf, 0x4e, 0x5e, 0x4e, 0x75, 0x8a, 0x41, 0x64, 0x00, 0x4e,
          0x56, 0xff, 0xfa, 0x01, 0x08, 0x2e, 0x2e, 0x00, 0xb6, 0xd0, 0x68,
          0x3e, 0x80, 0x2f, 0x0c, 0xa9, 0xfe, 0x64, 0x53, 0x69, 0x7a};
      std::array<uint8_t, 32> owner_padded = {};
      memcpy(owner_padded.data(), "o123", 4);
      memcpy(owner_padded.data() + 4, kPad.data(), 28);
      std::array<uint8_t, 16> digest = {};
      CryptMd5Generate(owner_padded, digest);
      for (int r = 0; r < 50; ++r) {
        CryptMd5Generate(digest, digest);
      }
      std::array<uint8_t, 32> owner_val = {};
      memcpy(owner_val.data(), "u123", 4);
      memcpy(owner_val.data() + 4, kPad.data(), 28);
      std::array<uint8_t, 16> ktmp = {};
      for (uint8_t iter = 0; iter <= 19; ++iter) {
        for (size_t j = 0; j < 16; ++j) {
          ktmp[j] = digest[j] ^ iter;
        }
        CryptArcFourCryptBlock(owner_val, ktmp);
      }
      enc_dict->SetNewFor<CPDF_String>("O", ByteString(ByteStringView(owner_val)));
      RetainPtr<const CPDF_Array> existing_id = raw_doc->GetFileIdentifier();
      RetainPtr<const CPDF_Array> effective_id = existing_id;
      if (!effective_id || effective_id->IsEmpty()) {
        auto id_arr = raw_doc->New<CPDF_Array>();
        std::array<uint8_t, 16> fixed_id = {
            1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
        id_arr->AppendNew<CPDF_String>(fixed_id, CPDF_String::DataType::kIsHex);
        id_arr->AppendNew<CPDF_String>(fixed_id, CPDF_String::DataType::kIsHex);
        raw_doc->SetPresetFileIdentifier(id_arr);
        effective_id = id_arr;
      }
      auto sec = pdfium::MakeRetain<CPDF_SecurityHandler>();
      sec->OnCreate(enc_dict.Get(), effective_id.Get(), "u123");
      CPDF_Document::PendingSecurity pending;
      pending.mode = CPDF_Document::PendingSecurityMode::kEncrypt;
      pending.encrypt_dict = std::move(enc_dict);
      pending.security_handler = std::move(sec);
      raw_doc->SetPendingSecurity(std::move(pending));
    } else {
      ASSERT_TRUE(EPDFBaidu_SetEncryptionEx(
          layer.get(), "u123", "o123", EPDF_PERM_PRINT | EPDF_PERM_COPY, mode,
          /*encrypt_metadata=*/1));
    }
    ASSERT_TRUE(EPDFLayer_CommitTransaction(layer.get()));
    int save_status = 0;
    ASSERT_TRUE(EPDFBaidu_SaveAsCopyToPathEx(layer.get(), enc_pdf.c_str(),
                                             FPDF_NO_INCREMENTAL, &save_status));
    layer.reset();
    EPDF_ReleaseBaseDocument(base);

    EPDF_BASE_DOCUMENT enc_base =
        EPDFBaidu_LoadBaseDocumentFromPath(enc_pdf.c_str(), "u123");
    ASSERT_TRUE(enc_base);
    ScopedFPDFDocument enc_layer(
        EPDFLayer_OpenLayer(enc_base, nullptr, "u123", &open_status));
    ASSERT_TRUE(enc_layer);
    ASSERT_TRUE(EPDF_IsEncrypted(enc_layer.get()));
    EXPECT_EQ(1, FPDFDoc_GetAttachmentCount(enc_layer.get()));
    FPDF_ATTACHMENT opened = FPDFDoc_GetAttachment(enc_layer.get(), 0);
    ASSERT_TRUE(opened);

    uint64_t sz = 0;
    EXPECT_TRUE(EPDFBaidu_AttachmentGetSize64(opened, &sz));
    EXPECT_EQ(256ULL * 1024ULL + 7ULL, sz);

    // Random-offset ReadRawBlock check over lazy decrypted view.
    CPDF_FileSpec spec(pdfium::WrapRetain(CPDFObjectFromFPDFAttachment(opened)));
    RetainPtr<const CPDF_Stream> fstream = spec.GetFileStream();
    ASSERT_TRUE(fstream);
    EXPECT_TRUE(fstream->IsFileBased());
    EXPECT_EQ(256ULL * 1024ULL + 7ULL, fstream->GetRawSize());
    const std::string expected_bytes = ReadWholeFile(src_path);
    std::array<uint8_t, 53> mid_slice = {};
    ASSERT_TRUE(fstream->ReadRawBlock(mid_slice, 131073));
    EXPECT_EQ(0, memcmp(mid_slice.data(), expected_bytes.data() + 131073,
                        mid_slice.size()));

    uint64_t out_sz = 0;
    char ext_sha[65] = {};
    ASSERT_TRUE(EPDFBaidu_AttachmentExtractToPath64(
        opened, ext_path.c_str(), 0, &out_sz, ext_sha, sizeof(ext_sha), &st));
    EXPECT_EQ(expected_bytes.size(), out_sz);
    EXPECT_STREQ(src_sha, ext_sha);
    EXPECT_EQ(expected_bytes, ReadWholeFile(ext_path));

    char dig_sha[65] = {};
    ASSERT_TRUE(EPDFBaidu_AttachmentDigestSha256(opened, 0, dig_sha,
                                                 sizeof(dig_sha), &st));
    EXPECT_STREQ(src_sha, dig_sha);

    enc_layer.reset();
    EPDF_ReleaseBaseDocument(enc_base);
  }
}

TEST_F(EPDFBaiduLargeFileEmbedderTest,
       SelfDeletingFileStreamAbortedTransactionCleanup) {
  ScopedTempDir tmp;
  ASSERT_TRUE(tmp.IsValid());

  const std::string src_path = tmp.Child("abort_src.bin");
  const std::string att_tmp = tmp.Child("abort_temp.tmp");
  const std::string base_pdf = tmp.Child("abort_base.pdf");
  {
    FILE* fp = fopen(src_path.c_str(), "wb");
    ASSERT_TRUE(fp);
    std::vector<uint8_t> buf(128 * 1024, 0x5A);
    ASSERT_EQ(buf.size(), fwrite(buf.data(), 1, buf.size(), fp));
    fclose(fp);
  }
  {
    ScopedFPDFDocument doc(FPDF_CreateNewDocument());
    ASSERT_TRUE(doc);
    ScopedFPDFPage page(FPDFPage_New(doc.get(), 0, 612, 792));
    ASSERT_TRUE(page);
    EXPECT_TRUE(FPDFPage_GenerateContent(page.get()));
    page.reset();
    int save_status = 0;
    ASSERT_TRUE(EPDFBaidu_SaveAsCopyToPathEx(doc.get(), base_pdf.c_str(),
                                             FPDF_NO_INCREMENTAL, &save_status));
  }

  EPDF_BASE_DOCUMENT base =
      EPDFBaidu_LoadBaseDocumentFromPath(base_pdf.c_str(), nullptr);
  ASSERT_TRUE(base);
  EPDFLayerOpenStatus open_status = EPDFLayerOpenStatus_kOpenFailed;
  ScopedFPDFDocument layer(
      EPDFLayer_OpenLayer(base, nullptr, nullptr, &open_status));
  ASSERT_TRUE(layer);
  ASSERT_TRUE(EPDFLayer_BeginTransaction(layer.get()));

  ScopedFPDFWideString name = GetFPDFWideString(L"abort.bin");
  FPDF_ATTACHMENT att = FPDFDoc_AddAttachment(layer.get(), name.get());
  ASSERT_TRUE(att);
  int st = -1;
  ASSERT_TRUE(EPDFBaidu_AttachmentWriteFromPath(
      layer.get(), att, src_path.c_str(), att_tmp.c_str(), nullptr, 0, &st));
  EXPECT_EQ(0, access(att_tmp.c_str(), F_OK));

  ASSERT_TRUE(EPDFLayer_AbortTransaction(layer.get()));
  EXPECT_NE(0, access(att_tmp.c_str(), F_OK));

  layer.reset();
  EPDF_ReleaseBaseDocument(base);
}

TEST_F(EPDFBaiduLargeFileEmbedderTest,
       AttachmentExtractToOwnedBufferRejectsOverLimitWithoutOom) {
  ScopedTempDir dir;
  ASSERT_TRUE(dir.IsValid());
  const std::string pdf_path = dir.Child("oversized_unfiltered_att.pdf");

  const uint64_t kStreamPayloadLen = 2300ULL * 1024ULL * 1024ULL;  // ~2.25 GiB
  std::string body_head = "%PDF-1.7\n";
  uint64_t off1 = body_head.size();
  body_head +=
      "1 0 obj\n<< /Type /Catalog /Pages 2 0 R /Names << /EmbeddedFiles << "
      "/Names [(huge.bin) 4 0 R] >> >> >>\nendobj\n";
  uint64_t off2 = body_head.size();
  body_head += "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n";
  uint64_t off3 = body_head.size();
  body_head +=
      "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] >>\n"
      "endobj\n";
  uint64_t off4 = body_head.size();
  body_head +=
      "4 0 obj\n<< /Type /Filespec /F (huge.bin) /UF (huge.bin) /EF << /F 5 "
      "0 R >> >>\nendobj\n";
  uint64_t off5 = body_head.size();
  {
    std::ostringstream oss;
    oss << "5 0 obj\n<< /Type /EmbeddedFile /Length " << kStreamPayloadLen
        << " /Params << /Size " << kStreamPayloadLen << " >> >>\nstream\n";
    body_head += oss.str();
  }
  const uint64_t stream_body_start = body_head.size();
  const uint64_t stream_body_end = stream_body_start + kStreamPayloadLen;
  const std::string stream_tail = "\nendstream\nendobj\n";

  int fd = ::open(pdf_path.c_str(), O_CREAT | O_RDWR | O_TRUNC, 0644);
  ASSERT_GE(fd, 0);
  ASSERT_TRUE(WriteAllAt(fd, 0, body_head.data(), body_head.size()));
  ASSERT_EQ(0, ::ftruncate(fd, static_cast<off_t>(stream_body_end)));

  uint64_t xref_off = stream_body_end + stream_tail.size();
  auto fmt_entry = [](uint64_t off) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%010llu 00000 n \n",
             static_cast<unsigned long long>(off));
    return std::string(buf);
  };
  std::string trailer = stream_tail;
  trailer += "xref\n0 6\n0000000000 65535 f \n";
  trailer += fmt_entry(off1);
  trailer += fmt_entry(off2);
  trailer += fmt_entry(off3);
  trailer += fmt_entry(off4);
  trailer += fmt_entry(off5);
  {
    std::ostringstream oss;
    oss << "trailer\n<< /Size 6 /Root 1 0 R >>\nstartxref\n"
        << xref_off << "\n%%EOF\n";
    trailer += oss.str();
  }
  ASSERT_TRUE(WriteAllAt(fd, static_cast<off_t>(stream_body_end),
                         trailer.data(), trailer.size()));
  ASSERT_EQ(0, ::close(fd));

  ScopedFPDFDocument doc(FPDF_LoadDocument(pdf_path.c_str(), nullptr));
  ASSERT_TRUE(doc);
  FPDF_ATTACHMENT att = FPDFDoc_GetAttachment(doc.get(), 0);
  ASSERT_TRUE(att);

  void* out_buf = nullptr;
  uint32_t out_size = 0;
  EPDFAttachmentExtractStatus status = EPDFAttachmentExtractStatus_kWriteFailed;
  EXPECT_FALSE(EPDFAttachment_ExtractFileToOwnedBuffer(
      att, 1024ULL * 1024ULL, &out_buf, &out_size, &status));
  EXPECT_EQ(EPDFAttachmentExtractStatus_kSizeLimitExceeded, status);
  EXPECT_EQ(nullptr, out_buf);
  EXPECT_EQ(0u, out_size);
}

namespace {

void AppendBe32(std::vector<uint8_t>* out, uint32_t v) {
  out->push_back(static_cast<uint8_t>((v >> 24) & 0xff));
  out->push_back(static_cast<uint8_t>((v >> 16) & 0xff));
  out->push_back(static_cast<uint8_t>((v >> 8) & 0xff));
  out->push_back(static_cast<uint8_t>(v & 0xff));
}

void AppendPngChunk(std::vector<uint8_t>* out,
                    const char type[4],
                    pdfium::span<const uint8_t> data) {
  AppendBe32(out, static_cast<uint32_t>(data.size()));
  const size_t type_pos = out->size();
  out->insert(out->end(), type, type + 4);
  out->insert(out->end(), data.begin(), data.end());
  const uint32_t crc = fxcodec::ComputeCrc32(
      0, pdfium::span(*out).subspan(type_pos, 4u + data.size()));
  AppendBe32(out, crc);
}

uint32_t ComputeAdler32(pdfium::span<const uint8_t> data) {
  uint32_t s1 = 1;
  uint32_t s2 = 0;
  for (uint8_t b : data) {
    s1 = (s1 + b) % 65521u;
    s2 = (s2 + s1) % 65521u;
  }
  return (s2 << 16) | s1;
}

// Build a deterministic valid PNG using uncompressed zlib stored blocks so
// tests can construct exact RGB / Gray / RGBA images (including >64 KiB IDAT)
// cleanly without needing private libpng/zlib test headers.
std::vector<uint8_t> BuildUncompressedPng(int width,
                                          int height,
                                          int color_type,
                                          uint8_t seed) {
  const int channels =
      color_type == 0 ? 1 : (color_type == 2 ? 3 : 4);
  const size_t row_bytes = 1 + static_cast<size_t>(width) * channels;
  std::vector<uint8_t> raw(row_bytes * static_cast<size_t>(height), 0);
  for (int y = 0; y < height; ++y) {
    uint8_t* row = raw.data() + static_cast<size_t>(y) * row_bytes;
    row[0] = 0;  // Filter None
    for (int x = 0; x < width; ++x) {
      for (int c = 0; c < channels; ++c) {
        row[1 + static_cast<size_t>(x) * channels + c] =
            static_cast<uint8_t>((seed + x * 17 + y * 31 + c * 73) & 0xff);
      }
    }
  }

  std::vector<uint8_t> zlib_stream;
  zlib_stream.push_back(0x78);
  zlib_stream.push_back(0x01);
  size_t offset = 0;
  while (offset < raw.size()) {
    const size_t block_len = std::min<size_t>(65535u, raw.size() - offset);
    const bool final_block = (offset + block_len == raw.size());
    zlib_stream.push_back(final_block ? 0x01 : 0x00);
    zlib_stream.push_back(static_cast<uint8_t>(block_len & 0xff));
    zlib_stream.push_back(static_cast<uint8_t>((block_len >> 8) & 0xff));
    const uint16_t nlen = static_cast<uint16_t>(~block_len);
    zlib_stream.push_back(static_cast<uint8_t>(nlen & 0xff));
    zlib_stream.push_back(static_cast<uint8_t>((nlen >> 8) & 0xff));
    zlib_stream.insert(zlib_stream.end(), raw.begin() + offset,
                       raw.begin() + offset + block_len);
    offset += block_len;
  }
  AppendBe32(&zlib_stream, ComputeAdler32(raw));

  std::vector<uint8_t> png = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
  std::vector<uint8_t> ihdr;
  AppendBe32(&ihdr, static_cast<uint32_t>(width));
  AppendBe32(&ihdr, static_cast<uint32_t>(height));
  ihdr.push_back(8);
  ihdr.push_back(static_cast<uint8_t>(color_type));
  ihdr.push_back(0);
  ihdr.push_back(0);
  ihdr.push_back(0);
  AppendPngChunk(&png, "IHDR", ihdr);

  // Split IDAT across two chunks when large to exercise multi-IDAT streaming.
  const size_t split =
      zlib_stream.size() > 16384 ? zlib_stream.size() / 2 : zlib_stream.size();
  AppendPngChunk(&png, "IDAT", pdfium::span(zlib_stream).first(split));
  if (split < zlib_stream.size()) {
    AppendPngChunk(&png, "IDAT", pdfium::span(zlib_stream).subspan(split));
  }
  AppendPngChunk(&png, "IEND", {});
  return png;
}

bool WriteBytesToFile(const std::string& path,
                      pdfium::span<const uint8_t> bytes) {
  FILE* fp = fopen(path.c_str(), "wb");
  if (!fp) {
    return false;
  }
  const bool ok =
      bytes.empty() || fwrite(bytes.data(), 1, bytes.size(), fp) == bytes.size();
  return fclose(fp) == 0 && ok;
}

}  // namespace

TEST_F(EPDFBaiduLargeFileEmbedderTest, StreamingPngAndJpegSniffAndImport) {
  ScopedTempDir tmp;
  ASSERT_TRUE(tmp.IsValid());

  const std::string rgb_png_path = tmp.Child("rgb_fast.png");
  const std::string gray_png_path = tmp.Child("gray_fast.png");
  const std::string rgba_png_path = tmp.Child("rgba_alpha.png");
  const std::string corrupt_png_path = tmp.Child("corrupt.png");
  const std::string big_app1_jpg_path = tmp.Child("big_app1.jpg");
  const std::string base_pdf_path = tmp.Child("base.pdf");

  const std::vector<uint8_t> rgb_png = BuildUncompressedPng(16, 12, 2, 11);
  const std::vector<uint8_t> gray_png = BuildUncompressedPng(20, 10, 0, 29);
  const std::vector<uint8_t> rgba_png = BuildUncompressedPng(14, 14, 6, 47);
  std::vector<uint8_t> corrupt_png = rgb_png;
  // Flip one byte in the first IDAT payload so CRC validation fails.
  corrupt_png[8 + 4 + 4 + 13 + 4 + 8 + 4] ^= 0xff;

  ASSERT_TRUE(WriteBytesToFile(rgb_png_path, rgb_png));
  ASSERT_TRUE(WriteBytesToFile(gray_png_path, gray_png));
  ASSERT_TRUE(WriteBytesToFile(rgba_png_path, rgba_png));
  ASSERT_TRUE(WriteBytesToFile(corrupt_png_path, corrupt_png));

  // Build JPEG with an inserted >64 KiB APP1 marker segment before SOF0.
  const std::string mona_path = PathService::GetTestFilePath("mona_lisa.jpg");
  ASSERT_FALSE(mona_path.empty());
  const std::string mona_raw = ReadWholeFile(mona_path);
  ASSERT_GT(mona_raw.size(), 100u);
  ASSERT_EQ(static_cast<uint8_t>(mona_raw[0]), 0xff);
  ASSERT_EQ(static_cast<uint8_t>(mona_raw[1]), 0xd8);
  std::vector<uint8_t> big_app1_jpg;
  big_app1_jpg.push_back(0xff);
  big_app1_jpg.push_back(0xd8);
  // Insert two 65,000-byte APP1 markers (total ~130 KiB before SOF0).
  for (int m = 0; m < 2; ++m) {
    big_app1_jpg.push_back(0xff);
    big_app1_jpg.push_back(0xe1);
    const uint16_t seg_len = 65000;
    big_app1_jpg.push_back(static_cast<uint8_t>(seg_len >> 8));
    big_app1_jpg.push_back(static_cast<uint8_t>(seg_len & 0xff));
    big_app1_jpg.insert(big_app1_jpg.end(), seg_len - 2, 0xaa);
  }
  big_app1_jpg.insert(big_app1_jpg.end(), mona_raw.begin() + 2, mona_raw.end());
  ASSERT_TRUE(WriteBytesToFile(big_app1_jpg_path, big_app1_jpg));

  int mime = 0;
  int w = 0;
  int h = 0;
  ASSERT_TRUE(EPDFBaidu_ImageSniffPath(rgb_png_path.c_str(), &mime, &w, &h));
  EXPECT_EQ(1, mime);
  EXPECT_EQ(16, w);
  EXPECT_EQ(12, h);

  ASSERT_TRUE(
      EPDFBaidu_ImageSniffPath(big_app1_jpg_path.c_str(), &mime, &w, &h));
  EXPECT_EQ(2, mime);
  EXPECT_EQ(120, w);
  EXPECT_EQ(120, h);

  {
    ScopedFPDFDocument doc(FPDF_CreateNewDocument());
    ASSERT_TRUE(doc);
    ScopedFPDFPage page(FPDFPage_New(doc.get(), 0, 200, 200));
    ASSERT_TRUE(page);
    EXPECT_TRUE(FPDFPage_GenerateContent(page.get()));
    page.reset();
    int save_status = 0;
    ASSERT_TRUE(EPDFBaidu_SaveAsCopyToPathEx(
        doc.get(), base_pdf_path.c_str(), FPDF_NO_INCREMENTAL, &save_status));
  }

  EPDF_BASE_DOCUMENT base =
      EPDFBaidu_LoadBaseDocumentFromPath(base_pdf_path.c_str(), nullptr);
  ASSERT_TRUE(base);
  EPDFLayerOpenStatus open_status = EPDFLayerOpenStatus_kOpenFailed;
  ScopedFPDFDocument layer(
      EPDFLayer_OpenLayer(base, nullptr, nullptr, &open_status));
  ASSERT_TRUE(layer);

  // Corrupt PNG rejection must not create a temp file or mutate pages.
  ASSERT_TRUE(EPDFLayer_BeginTransaction(layer.get()));
  const std::string bad_tmp = tmp.Child("bad_img.tmp");
  const int page_idx = 0;
  int path_status = -1;
  char sha_hex[65] = {};
  EXPECT_FALSE(EPDFBaidu_PageSetDecorationsFromPath(
      layer.get(), &page_idx, 1,
      "{\"kind\":\"background\",\"asContent\":true,\"fit\":\"stretch\"}",
      corrupt_png_path.c_str(), bad_tmp.c_str(), nullptr, sha_hex,
      sizeof(sha_hex), &path_status));
  EXPECT_NE(0, access(bad_tmp.c_str(), F_OK));
  ASSERT_TRUE(EPDFLayer_AbortTransaction(layer.get()));

  // Stream RGB PNG as full-bleed page content, plus Gray & RGBA & JPEG as
  // stamp drawings, save combined PDF, and verify reopen renders non-empty.
  ASSERT_TRUE(EPDFLayer_BeginTransaction(layer.get()));
  const std::string bg_tmp = tmp.Child("bg.tmp");
  ASSERT_TRUE(EPDFBaidu_PageSetDecorationsFromPath(
      layer.get(), &page_idx, 1,
      "{\"kind\":\"background\",\"asContent\":true,\"fit\":\"stretch\"}",
      rgb_png_path.c_str(), bg_tmp.c_str(), nullptr, sha_hex, sizeof(sha_hex),
      &path_status));
  EXPECT_EQ(0, path_status);
  EXPECT_EQ(0, access(bg_tmp.c_str(), F_OK));

  const std::string gray_tmp = tmp.Child("gray.tmp");
  const std::string rgba_tmp = tmp.Child("rgba.tmp");
  const std::string rgba_smask_tmp = tmp.Child("rgba_smask.tmp");
  const std::string jpg_tmp = tmp.Child("jpg.tmp");
  int dw = 0;
  int dh = 0;
  EXPECT_GT(EPDFBaidu_DocImportImageDrawingFromPath(
                layer.get(), gray_png_path.c_str(), gray_tmp.c_str(), nullptr,
                &dw, &dh, sha_hex, sizeof(sha_hex), &path_status),
            0u);
  EXPECT_EQ(20, dw);
  EXPECT_EQ(10, dh);

  EXPECT_GT(EPDFBaidu_DocImportImageDrawingFromPath(
                layer.get(), rgba_png_path.c_str(), rgba_tmp.c_str(),
                rgba_smask_tmp.c_str(), &dw, &dh, sha_hex, sizeof(sha_hex),
                &path_status),
            0u);
  EXPECT_EQ(14, dw);
  EXPECT_EQ(14, dh);
  EXPECT_EQ(0, access(rgba_smask_tmp.c_str(), F_OK));

  EXPECT_GT(EPDFBaidu_DocImportImageDrawingFromPath(
                layer.get(), big_app1_jpg_path.c_str(), jpg_tmp.c_str(),
                nullptr, &dw, &dh, sha_hex, sizeof(sha_hex), &path_status),
            0u);
  EXPECT_EQ(120, dw);
  EXPECT_EQ(120, dh);
  ASSERT_TRUE(EPDFLayer_CommitTransaction(layer.get()));

  const std::string saved_pdf = tmp.Child("saved_streamed.pdf");
  int save_status = 0;
  ASSERT_TRUE(EPDFBaidu_SaveAsCopyToPathEx(layer.get(), saved_pdf.c_str(),
                                           FPDF_NO_INCREMENTAL, &save_status));

  layer.reset();
  EPDF_ReleaseBaseDocument(base);
  // Temp files must be unlinked once the layer closes.
  EXPECT_NE(0, access(bg_tmp.c_str(), F_OK));
  EXPECT_NE(0, access(rgba_smask_tmp.c_str(), F_OK));
  EXPECT_NE(0, access(jpg_tmp.c_str(), F_OK));

  ScopedFPDFDocument reopened(FPDF_LoadDocument(saved_pdf.c_str(), nullptr));
  ASSERT_TRUE(reopened);
  EXPECT_EQ(1, FPDF_GetPageCount(reopened.get()));
  ScopedFPDFPage rpage(FPDF_LoadPage(reopened.get(), 0));
  ASSERT_TRUE(rpage);
  ScopedFPDFBitmap bmp(FPDFBitmap_Create(64, 64, 0));
  FPDFBitmap_FillRect(bmp.get(), 0, 0, 64, 64, 0xffffffff);
  FPDF_RenderPageBitmap(bmp.get(), rpage.get(), 0, 0, 64, 64, 0, 0);
  const uint8_t* pixels = static_cast<const uint8_t*>(FPDFBitmap_GetBuffer(bmp.get()));
  bool has_non_white = false;
  for (int i = 0; i < 64 * 64 * 4; i += 4) {
    if (pixels[i] != 0xff || pixels[i + 1] != 0xff || pixels[i + 2] != 0xff) {
      has_non_white = true;
      break;
    }
  }
  EXPECT_TRUE(has_non_white);
}

TEST_F(EPDFBaiduLargeFileEmbedderTest,
       LargeImageCanonicalDigestAndLayerFileStreamUndo) {
  ScopedTempDir tmp;
  ASSERT_TRUE(tmp.IsValid());

  // 160x160 RGB stored-block PNG => ~77 KiB compressed IDAT (> 64 KiB
  // kLazyFileStreamThreshold) so it exercises large-stream digest & ref undo.
  const std::string big_png_path = tmp.Child("over_64k_rgb.png");
  const std::vector<uint8_t> big_png = BuildUncompressedPng(160, 160, 2, 5);
  ASSERT_GT(big_png.size(), 70u * 1024u);
  ASSERT_TRUE(WriteBytesToFile(big_png_path, big_png));

  const std::string base_pdf_path = tmp.Child("undo_base.pdf");
  {
    ScopedFPDFDocument doc(FPDF_CreateNewDocument());
    ASSERT_TRUE(doc);
    ScopedFPDFPage page(FPDFPage_New(doc.get(), 0, 300, 300));
    ASSERT_TRUE(page);
    EXPECT_TRUE(FPDFPage_GenerateContent(page.get()));
    page.reset();
    int save_status = 0;
    ASSERT_TRUE(EPDFBaidu_SaveAsCopyToPathEx(
        doc.get(), base_pdf_path.c_str(), FPDF_NO_INCREMENTAL, &save_status));
  }

  EPDF_BASE_DOCUMENT base =
      EPDFBaidu_LoadBaseDocumentFromPath(base_pdf_path.c_str(), nullptr);
  ASSERT_TRUE(base);
  EPDFLayerOpenStatus open_status = EPDFLayerOpenStatus_kOpenFailed;
  ScopedFPDFDocument layer(
      EPDFLayer_OpenLayer(base, nullptr, nullptr, &open_status));
  ASSERT_TRUE(layer);
  ASSERT_TRUE(EPDFBaidu_LayerSetRetainFileStreamReferences(layer.get(), true));

  // Verify EPDFBaidu_DocDigestDictCanonicalSha256 matches exact bytes of
  // EPDFDoc_ExportDictCanonicalToOwnedBuffer + suffix on small base page.
  const uint32_t page0_obj = EPDFDoc_GetPageObjectNumberByIndex(layer.get(), 0);
  ASSERT_GT(page0_obj, 0u);
  char fast_hex0[65] = {};
  ASSERT_TRUE(EPDFBaidu_DocDigestDictCanonicalSha256(
      layer.get(), page0_obj, "Annots Contents Resources", "Parent",
      "\nturn 0", fast_hex0, sizeof(fast_hex0)));
  {
    unsigned long csize = 0;
    void* cbuf = EPDFDoc_ExportDictCanonicalToOwnedBuffer(
        layer.get(), page0_obj, "Annots Contents Resources", "Parent", &csize);
    ASSERT_TRUE(cbuf);
    std::vector<uint8_t> combined(static_cast<const uint8_t*>(cbuf),
                                  static_cast<const uint8_t*>(cbuf) + csize);
    EPDF_FreeBuffer(cbuf);
    const char suffix[] = "\nturn 0";
    combined.insert(combined.end(), suffix, suffix + sizeof(suffix) - 1);
    std::array<uint8_t, 32> raw_digest = {};
    unsigned long digest_len = raw_digest.size();
    ASSERT_TRUE(EPDF_DigestBuffer(combined.data(), combined.size(),
                                  EPDF_DIGEST_SHA256, raw_digest.data(),
                                  &digest_len));
    ASSERT_EQ(digest_len, 32u);
    char expected_hex[65] = {};
    for (size_t i = 0; i < 32; ++i) {
      snprintf(expected_hex + i * 2, 3, "%02x", raw_digest[i]);
    }
    EXPECT_STREQ(expected_hex, fast_hex0);
  }

  // Insert a new page and populate it from big_png_path.
  ASSERT_TRUE(EPDFLayer_BeginTransaction(layer.get()));
  {
    ScopedFPDFPage img_page(FPDFPage_New(layer.get(), 1, 160, 160));
    ASSERT_TRUE(img_page);
  }
  const uint32_t img_page_obj =
      EPDFDoc_GetPageObjectNumberByIndex(layer.get(), 1);
  ASSERT_GT(img_page_obj, 0u);
  const int p1_idx = 1;
  const std::string page_tmp = tmp.Child("big_page_stream.tmp");
  int path_status = -1;
  char sha_hex[65] = {};
  ASSERT_TRUE(EPDFBaidu_PageSetDecorationsFromPath(
      layer.get(), &p1_idx, 1,
      "{\"kind\":\"background\",\"asContent\":true,\"fit\":\"stretch\"}",
      big_png_path.c_str(), page_tmp.c_str(), nullptr, sha_hex,
      sizeof(sha_hex), &path_status));
  ASSERT_TRUE(EPDFLayer_CommitTransaction(layer.get()));

  // Digest must reflect rotation suffix and stay invariant across save.
  char p1_dig_before[65] = {};
  char p1_dig_turn90[65] = {};
  ASSERT_TRUE(EPDFBaidu_DocDigestDictCanonicalSha256(
      layer.get(), img_page_obj, "Annots Contents Resources", "Parent",
      "\nturn 0", p1_dig_before, sizeof(p1_dig_before)));
  ASSERT_TRUE(EPDFBaidu_DocDigestDictCanonicalSha256(
      layer.get(), img_page_obj, "Annots Contents Resources", "Parent",
      "\nturn 90", p1_dig_turn90, sizeof(p1_dig_turn90)));
  EXPECT_STRNE(p1_dig_before, p1_dig_turn90);

  // Single-page and multi-page capture with >70 KiB stream must be < 4 KiB.
  unsigned long cap_len = 0;
  void* single_cap_buf =
      EPDFPage_ExportRawToOwnedBuffer(layer.get(), img_page_obj, &cap_len);
  ASSERT_TRUE(single_cap_buf);
  EXPECT_LT(cap_len, 4096UL);
  std::vector<uint8_t> single_cap(
      static_cast<const uint8_t*>(single_cap_buf),
      static_cast<const uint8_t*>(single_cap_buf) + cap_len);
  EPDF_FreeBuffer(single_cap_buf);

  unsigned long multi_len = 0;
  void* multi_cap_buf = EPDFBaidu_PagesExportRawToOwnedBuffer(
      layer.get(), &img_page_obj, 1, &multi_len);
  ASSERT_TRUE(multi_cap_buf);
  EXPECT_LT(multi_len, 4096UL);
  std::vector<uint8_t> multi_cap(
      static_cast<const uint8_t*>(multi_cap_buf),
      static_cast<const uint8_t*>(multi_cap_buf) + multi_len);
  EPDF_FreeBuffer(multi_cap_buf);

  // Foreign / disabled-ref layer must reject /LayerFileStreams capture import.
  {
    ScopedFPDFDocument foreign_layer(
        EPDFLayer_OpenLayer(base, nullptr, nullptr, &open_status));
    ASSERT_TRUE(foreign_layer);
    ASSERT_TRUE(EPDFLayer_BeginTransaction(foreign_layer.get()));
    EXPECT_FALSE(EPDFPage_ImportRaw(foreign_layer.get(), single_cap.data(),
                                    single_cap.size()));
    ASSERT_TRUE(EPDFBaidu_LayerSetRetainFileStreamReferences(
        foreign_layer.get(), true));
    EXPECT_FALSE(EPDFPage_ImportRaw(foreign_layer.get(), single_cap.data(),
                                    single_cap.size()));
    ASSERT_TRUE(EPDFLayer_AbortTransaction(foreign_layer.get()));
  }

  // Delete page 1, save while undone, restore via EPDFPage_ImportRaw, save again.
  ASSERT_TRUE(EPDFLayer_BeginTransaction(layer.get()));
  ASSERT_TRUE(EPDFDoc_DeletePageByObjectNumber(layer.get(), img_page_obj));
  ASSERT_TRUE(EPDFLayer_CommitTransaction(layer.get()));
  EXPECT_EQ(1, FPDF_GetPageCount(layer.get()));

  const std::string interim_pdf = tmp.Child("interim_undone.pdf");
  int save_status = 0;
  ASSERT_TRUE(EPDFBaidu_SaveAsCopyToPathEx(layer.get(), interim_pdf.c_str(),
                                           FPDF_NO_INCREMENTAL, &save_status));

  ASSERT_TRUE(EPDFLayer_BeginTransaction(layer.get()));
  ASSERT_TRUE(
      EPDFPage_ImportRaw(layer.get(), single_cap.data(), single_cap.size()));
  ASSERT_TRUE(EPDFLayer_CommitTransaction(layer.get()));
  EXPECT_EQ(2, FPDF_GetPageCount(layer.get()));

  // Re-test multi-page import roundtrip too.
  ASSERT_TRUE(EPDFLayer_BeginTransaction(layer.get()));
  ASSERT_TRUE(EPDFDoc_DeletePageByObjectNumber(layer.get(), img_page_obj));
  ASSERT_TRUE(EPDFLayer_CommitTransaction(layer.get()));
  ASSERT_TRUE(EPDFLayer_BeginTransaction(layer.get()));
  ASSERT_TRUE(
      EPDFBaidu_PagesImportRaw(layer.get(), multi_cap.data(), multi_cap.size()));
  ASSERT_TRUE(EPDFLayer_CommitTransaction(layer.get()));
  EXPECT_EQ(2, FPDF_GetPageCount(layer.get()));

  // Digest after restore matches before!
  char p1_dig_after[65] = {};
  ASSERT_TRUE(EPDFBaidu_DocDigestDictCanonicalSha256(
      layer.get(), img_page_obj, "Annots Contents Resources", "Parent",
      "\nturn 0", p1_dig_after, sizeof(p1_dig_after)));
  EXPECT_STREQ(p1_dig_before, p1_dig_after);

  // Also test >64 KiB stamp drawing + annot capture < 4 KiB + undo/redo!
  const std::string stamp_tmp = tmp.Child("big_stamp_stream.tmp");
  int dw = 0;
  int dh = 0;
  ASSERT_TRUE(EPDFLayer_BeginTransaction(layer.get()));
  const uint32_t drawing_obj = EPDFBaidu_DocImportImageDrawingFromPath(
      layer.get(), big_png_path.c_str(), stamp_tmp.c_str(), nullptr, &dw, &dh,
      sha_hex, sizeof(sha_hex), &path_status);
  ASSERT_GT(drawing_obj, 0u);
  {
    ScopedFPDFPage page0(FPDF_LoadPage(layer.get(), 0));
    ASSERT_TRUE(page0);
    ScopedFPDFAnnotation stamp(FPDFPage_CreateAnnot(page0.get(), FPDF_ANNOT_STAMP));
    ASSERT_TRUE(stamp);
    FS_RECTF rect{20.0f, 180.0f, 180.0f, 20.0f};
    ASSERT_TRUE(EPDFAnnot_SetRect(stamp.get(), &rect));
    ASSERT_TRUE(
        EPDFAnnot_SetDrawing(stamp.get(), drawing_obj, EPDF_STAMP_FIT_CONTAIN));
  }
  ASSERT_TRUE(EPDFLayer_CommitTransaction(layer.get()));

  unsigned long annot_cap_len = 0;
  const int annot_idx = 0;
  void* annot_cap_buf = EPDFPage_ExportAnnotsRawToOwnedBuffer(
      layer.get(), 0, &annot_idx, 1, &annot_cap_len);
  ASSERT_TRUE(annot_cap_buf);
  EXPECT_LT(annot_cap_len, 4096UL);
  std::vector<uint8_t> annot_cap(
      static_cast<const uint8_t*>(annot_cap_buf),
      static_cast<const uint8_t*>(annot_cap_buf) + annot_cap_len);
  EPDF_FreeBuffer(annot_cap_buf);

  ASSERT_TRUE(EPDFLayer_BeginTransaction(layer.get()));
  {
    ScopedFPDFPage page0(FPDF_LoadPage(layer.get(), 0));
    ASSERT_TRUE(page0);
    EXPECT_TRUE(FPDFPage_RemoveAnnot(page0.get(), 0));
  }
  ASSERT_TRUE(EPDFLayer_CommitTransaction(layer.get()));
  ASSERT_TRUE(EPDFLayer_BeginTransaction(layer.get()));
  ASSERT_TRUE(EPDFPage_ImportAnnotsRaw(layer.get(), 0, annot_cap.data(),
                                       annot_cap.size()));
  ASSERT_TRUE(EPDFLayer_CommitTransaction(layer.get()));

  const std::string final_pdf = tmp.Child("final_restored.pdf");
  ASSERT_TRUE(EPDFBaidu_SaveAsCopyToPathEx(layer.get(), final_pdf.c_str(),
                                           FPDF_NO_INCREMENTAL, &save_status));

  layer.reset();
  EPDF_ReleaseBaseDocument(base);

  ScopedFPDFDocument reopened(FPDF_LoadDocument(final_pdf.c_str(), nullptr));
  ASSERT_TRUE(reopened);
  EXPECT_EQ(2, FPDF_GetPageCount(reopened.get()));
  ScopedFPDFPage page1(FPDF_LoadPage(reopened.get(), 1));
  ASSERT_TRUE(page1);
  ScopedFPDFBitmap bmp(FPDFBitmap_Create(64, 64, 0));
  FPDFBitmap_FillRect(bmp.get(), 0, 0, 64, 64, 0xffffffff);
  FPDF_RenderPageBitmap(bmp.get(), page1.get(), 0, 0, 64, 64, 0, 0);
  const uint8_t* pixels = static_cast<const uint8_t*>(FPDFBitmap_GetBuffer(bmp.get()));
  bool has_non_white = false;
  for (int i = 0; i < 64 * 64 * 4; i += 4) {
    if (pixels[i] != 0xff || pixels[i + 1] != 0xff || pixels[i + 2] != 0xff) {
      has_non_white = true;
      break;
    }
  }
  EXPECT_TRUE(has_non_white);
}

namespace {

std::vector<uint8_t> BuildDeflatedRgbaPng(int width,
                                          int height,
                                          uint8_t alpha_value) {
  const size_t row_bytes = 1 + static_cast<size_t>(width) * 4;
  std::vector<uint8_t> raw(row_bytes * static_cast<size_t>(height), 0);
  for (int y = 0; y < height; ++y) {
    uint8_t* row = raw.data() + static_cast<size_t>(y) * row_bytes;
    row[0] = 0;
    for (int x = 0; x < width; ++x) {
      row[1 + static_cast<size_t>(x) * 4 + 0] = static_cast<uint8_t>((x * 7 + y) & 0xff);
      row[1 + static_cast<size_t>(x) * 4 + 1] = static_cast<uint8_t>((x * 13 + y * 3) & 0xff);
      row[1 + static_cast<size_t>(x) * 4 + 2] = static_cast<uint8_t>((x + y * 19) & 0xff);
      row[1 + static_cast<size_t>(x) * 4 + 3] = alpha_value;
    }
  }
  DataVector<uint8_t> compressed = FlateModule::Encode(raw, 1);
  std::vector<uint8_t> png = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
  std::vector<uint8_t> ihdr;
  AppendBe32(&ihdr, static_cast<uint32_t>(width));
  AppendBe32(&ihdr, static_cast<uint32_t>(height));
  ihdr.push_back(8);
  ihdr.push_back(6);  // RGBA
  ihdr.push_back(0);
  ihdr.push_back(0);
  ihdr.push_back(0);
  AppendPngChunk(&png, "IHDR", ihdr);
  AppendPngChunk(&png, "IDAT", compressed);
  AppendPngChunk(&png, "IEND", {});
  return png;
}

}  // namespace

TEST_F(EPDFBaiduLargeFileEmbedderTest,
       OpaqueRgbaOmitsSMaskAndLargePngRendersViaPreviewMip) {
  ScopedTempDir tmp;
  ASSERT_TRUE(tmp.IsValid());

  // 1) Opaque RGBA PNG (alpha == 255) omits /SMask and unlinks unused smask temp file.
  const std::string opaque_path = tmp.Child("opaque_rgba.png");
  const std::string trans_path = tmp.Child("translucent_rgba.png");
  ASSERT_TRUE(WriteBytesToFile(opaque_path, BuildDeflatedRgbaPng(64, 64, 255)));
  ASSERT_TRUE(WriteBytesToFile(trans_path, BuildDeflatedRgbaPng(64, 64, 128)));

  // 2) >32 MiB decoded (>4 MiB compressed or raw large) RGB/RGBA PNG exercises PreviewMip +
  //    DownsamplingScanlineDecoder + CPDF_DecodedImageStore level reuse across screen/thumb sizes.
  const std::string huge_opaque_rgba_path = tmp.Child("huge_opaque_rgba.png");
  ASSERT_TRUE(
      WriteBytesToFile(huge_opaque_rgba_path, BuildDeflatedRgbaPng(3600, 3200, 255)));

  const std::string base_pdf = tmp.Child("rgba_base.pdf");
  {
    ScopedFPDFDocument doc(FPDF_CreateNewDocument());
    ASSERT_TRUE(doc);
    ScopedFPDFPage page(FPDFPage_New(doc.get(), 0, 3600, 3200));
    ASSERT_TRUE(page);
    EXPECT_TRUE(FPDFPage_GenerateContent(page.get()));
    page.reset();
    int save_status = 0;
    ASSERT_TRUE(EPDFBaidu_SaveAsCopyToPathEx(doc.get(), base_pdf.c_str(),
                                             FPDF_NO_INCREMENTAL, &save_status));
  }

  EPDF_SetDecodedImageBudget(64ULL * 1024ULL * 1024ULL);

  EPDF_BASE_DOCUMENT base =
      EPDFBaidu_LoadBaseDocumentFromPath(base_pdf.c_str(), nullptr);
  ASSERT_TRUE(base);
  EPDFLayerOpenStatus open_status = EPDFLayerOpenStatus_kOpenFailed;
  ScopedFPDFDocument layer(
      EPDFLayer_OpenLayer(base, nullptr, nullptr, &open_status));
  ASSERT_TRUE(layer);

  ASSERT_TRUE(EPDFLayer_BeginTransaction(layer.get()));
  const std::string opq_rgb_tmp = tmp.Child("opq_rgb.tmp");
  const std::string opq_smask_tmp = tmp.Child("opq_smask.tmp");
  int dw = 0;
  int dh = 0;
  int st = -1;
  const unsigned int opq_draw = EPDFBaidu_DocImportImageDrawingFromPath(
      layer.get(), opaque_path.c_str(), opq_rgb_tmp.c_str(),
      opq_smask_tmp.c_str(), &dw, &dh, nullptr, 0, &st);
  ASSERT_GT(opq_draw, 0u);
  EXPECT_EQ(0, access(opq_rgb_tmp.c_str(), F_OK));
  // Opaque RGBA must NOT retain or attach /SMask temp file!
  EXPECT_NE(0, access(opq_smask_tmp.c_str(), F_OK));

  const std::string tr_rgb_tmp = tmp.Child("tr_rgb.tmp");
  const std::string tr_smask_tmp = tmp.Child("tr_smask.tmp");
  const unsigned int tr_draw = EPDFBaidu_DocImportImageDrawingFromPath(
      layer.get(), trans_path.c_str(), tr_rgb_tmp.c_str(), tr_smask_tmp.c_str(),
      &dw, &dh, nullptr, 0, &st);
  ASSERT_GT(tr_draw, 0u);
  EXPECT_EQ(0, access(tr_smask_tmp.c_str(), F_OK));

  // Stream huge 3600x3200 (~34.5 MiB decoded) opaque RGBA onto page 0, verify no SMask
  // and verify rendering at screen (900x800) & thumbnail (180x160) succeeds cleanly.
  const int p0 = 0;
  const std::string huge_tmp = tmp.Child("huge_rgb.tmp");
  const std::string huge_smask_tmp = tmp.Child("huge_smask.tmp");
  ASSERT_TRUE(EPDFBaidu_PageSetDecorationsFromPath(
      layer.get(), &p0, 1,
      "{\"kind\":\"background\",\"asContent\":true,\"fit\":\"stretch\"}",
      huge_opaque_rgba_path.c_str(), huge_tmp.c_str(), huge_smask_tmp.c_str(),
      nullptr, 0, &st));
  EXPECT_EQ(0, access(huge_tmp.c_str(), F_OK));
  EXPECT_NE(0, access(huge_smask_tmp.c_str(), F_OK));
  ASSERT_TRUE(EPDFLayer_CommitTransaction(layer.get()));

  {
    ScopedFPDFPage page0(FPDF_LoadPage(layer.get(), 0));
    ASSERT_TRUE(page0);
    ScopedFPDFBitmap screen_bmp(FPDFBitmap_Create(900, 800, 0));
    FPDFBitmap_FillRect(screen_bmp.get(), 0, 0, 900, 800, 0xffffffff);
    FPDF_RenderPageBitmap(screen_bmp.get(), page0.get(), 0, 0, 900, 800, 0, 0);
    const uint8_t* px =
        static_cast<const uint8_t*>(FPDFBitmap_GetBuffer(screen_bmp.get()));
    bool non_white = false;
    for (int i = 0; i < 900 * 800 * 4; i += 4) {
      if (px[i] != 0xff || px[i + 1] != 0xff || px[i + 2] != 0xff) {
        non_white = true;
        break;
      }
    }
    EXPECT_TRUE(non_white);
  }
  {
    ScopedFPDFPage page0(FPDF_LoadPage(layer.get(), 0));
    ASSERT_TRUE(page0);
    ScopedFPDFBitmap thumb_bmp(FPDFBitmap_Create(180, 160, 0));
    FPDFBitmap_FillRect(thumb_bmp.get(), 0, 0, 180, 160, 0xffffffff);
    FPDF_RenderPageBitmap(thumb_bmp.get(), page0.get(), 0, 0, 180, 160, 0, 0);
    const uint8_t* px =
        static_cast<const uint8_t*>(FPDFBitmap_GetBuffer(thumb_bmp.get()));
    bool non_white = false;
    for (int i = 0; i < 180 * 160 * 4; i += 4) {
      if (px[i] != 0xff || px[i + 1] != 0xff || px[i + 2] != 0xff) {
        non_white = true;
        break;
      }
    }
    EXPECT_TRUE(non_white);
  }

  EPDF_SetDecodedImageBudget(0);
  layer.reset();
  EPDF_ReleaseBaseDocument(base);
}

TEST_F(EPDFBaiduLargeFileEmbedderTest,
       TwoPointTwoGiBCumulativeXRefFor32BitPrevViewers) {
  ScopedTempDir tmp;
  ASSERT_TRUE(tmp.IsValid());

  auto append_be32 = [](std::vector<uint8_t>* out, uint32_t v) {
    out->push_back(static_cast<uint8_t>((v >> 24) & 0xff));
    out->push_back(static_cast<uint8_t>((v >> 16) & 0xff));
    out->push_back(static_cast<uint8_t>((v >> 8) & 0xff));
    out->push_back(static_cast<uint8_t>(v & 0xff));
  };

  auto render_has_non_white = [](FPDF_PAGE page) {
    ScopedFPDFBitmap bmp(FPDFBitmap_Create(64, 64, 0));
    FPDFBitmap_FillRect(bmp.get(), 0, 0, 64, 64, 0xffffffff);
    FPDF_RenderPageBitmap(bmp.get(), page, 0, 0, 64, 64, 0, 0);
    const uint8_t* px =
        static_cast<const uint8_t*>(FPDFBitmap_GetBuffer(bmp.get()));
    for (int i = 0; i < 64 * 64 * 4; i += 4) {
      if (px[i] != 0xff || px[i + 1] != 0xff || px[i + 2] != 0xff) {
        return true;
      }
    }
    return false;
  };

  // Part A: Classic ASCII xref base above INT32_MAX (~2.024 GiB).
  {
    constexpr uint64_t kTailOffset = 2173346000ULL;
    const std::string base_path = tmp.Child("base_2g_ascii.pdf");
    const std::string delta_path = tmp.Child("delta_2g_ascii.bin");
    const std::string artifact_path = tmp.Child("artifact_2g_ascii.lyr");
    const std::string combined_path = tmp.Child("combined_2g_ascii.pdf");

    const char* kContent = "0 0 0 rg 50 50 300 300 re f\n";
    const size_t content_len = strlen(kContent);

    std::string tail;
    const uint64_t off1 = kTailOffset + tail.size();
    tail += "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n";
    const uint64_t off2 = kTailOffset + tail.size();
    tail += "2 0 obj\n<< /Type /Pages /Kids [3 0 R 4 0 R] /Count 2 >>\nendobj\n";
    const uint64_t off3 = kTailOffset + tail.size();
    tail +=
        "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] "
        "/Contents 5 0 R >>\nendobj\n";
    const uint64_t off4 = kTailOffset + tail.size();
    tail +=
        "4 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] "
        "/Contents 6 0 R >>\nendobj\n";
    const uint64_t off5 = kTailOffset + tail.size();
    tail += "5 0 obj\n<< /Length " + std::to_string(content_len) +
            " >>\nstream\n" + kContent + "endstream\nendobj\n";
    const uint64_t off6 = kTailOffset + tail.size();
    tail += "6 0 obj\n<< /Length " + std::to_string(content_len) +
            " >>\nstream\n" + kContent + "endstream\nendobj\n";
    const uint64_t xref_offset = kTailOffset + tail.size();
    ASSERT_GT(xref_offset, 0x7fffffffULL);
    tail += "xref\r\n0 7\r\n0000000000 65535 f\r\n";
    for (uint64_t off : {off1, off2, off3, off4, off5, off6}) {
      tail += Format10Digit(off) + " 00000 n\r\n";
    }
    tail += "trailer\r\n<< /Size 7 /Root 1 0 R >>\r\nstartxref\r\n" +
            std::to_string(xref_offset) + "\r\n%%EOF\r\n";
    const uint64_t file_size = kTailOffset + tail.size();

    int fd = open(base_path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0644);
    ASSERT_GE(fd, 0);
    static constexpr char kHeader[] = "%PDF-1.5\n%\xe2\xe3\xcf\xd3\n";
    ASSERT_TRUE(WriteAllAt(fd, 0, kHeader, sizeof(kHeader) - 1));
    ASSERT_TRUE(WriteAllAt(fd, static_cast<off_t>(kTailOffset), tail.data(),
                           tail.size()));
    close(fd);
    ASSERT_TRUE(CloneSparseLargePdf(base_path, combined_path, kTailOffset,
                                    file_size));

    EPDF_BASE_DOCUMENT base =
        EPDFBaidu_LoadBaseDocumentFromPath(base_path.c_str(), nullptr);
    ASSERT_TRUE(base);
    constexpr std::array<uint8_t, 32> kPresetShaA = {1};
    EPDF_SetBaseDocumentSha256(base, kPresetShaA.data());
    EPDFLayerOpenStatus open_status = EPDFLayerOpenStatus_kOpenFailed;
    ScopedFPDFDocument layer(
        EPDFLayer_OpenLayer(base, nullptr, nullptr, &open_status));
    ASSERT_TRUE(layer);
    EXPECT_EQ(2, FPDF_GetPageCount(layer.get()));

    // Edit only page 0 so untouched page 1 (objs 4, 6) stays in base.
    ASSERT_TRUE(AddSquareAnnotationAndCommit(layer.get()));

    // Verify CPDF_Creator::object_offsets() contains ONLY newly emitted objects.
    auto check_stream = pdfium::MakeRetain<StringArchiveWriteStream>();
    std::map<uint32_t, FX_FILESIZE> emitted_offsets;
    {
      CPDF_Creator creator(CPDFDocumentFromFPDFDocument(layer.get()),
                           check_stream);
      ASSERT_TRUE(creator.Create(
          Mask<CPDF_Creator::CreateFlags>{
              CPDF_Creator::CreateFlags::kIncremental,
              CPDF_Creator::CreateFlags::kIncrementalAppendOnly},
          15));
      emitted_offsets = creator.object_offsets();
    }
    EXPECT_EQ(0u, emitted_offsets.count(4u));
    EXPECT_EQ(0u, emitted_offsets.count(6u));
    EXPECT_NE(check_stream->data().find("xref\r\n0 "), std::string::npos);
    EXPECT_NE(check_stream->data().find("/Prev "), std::string::npos);
    EXPECT_NE(check_stream->data().find(Format10Digit(off4) + " 00000 n\r\n"),
              std::string::npos);
    EXPECT_NE(check_stream->data().find(Format10Digit(off6) + " 00000 n\r\n"),
              std::string::npos);

    int save_status = -1;
    FPDF_BOOL changed = false;
    ASSERT_TRUE(EPDFBaidu_SaveLayerDeltaToPathEx(
        layer.get(), delta_path.c_str(), /*append=*/false, &save_status,
        &changed));
    EXPECT_EQ(EPDFLayerSaveStatus_kSuccess, save_status);
    ASSERT_TRUE(changed);
    const std::string delta_bytes = ReadWholeFile(delta_path);
    EXPECT_NE(delta_bytes.find("xref\r\n0 "), std::string::npos);
    EXPECT_NE(delta_bytes.find("/Prev "), std::string::npos);
    EXPECT_NE(delta_bytes.find(Format10Digit(off4) + " 00000 n\r\n"),
              std::string::npos);

    ASSERT_TRUE(EPDFBaidu_SaveLayerDeltaToPathEx(
        layer.get(), combined_path.c_str(), /*append=*/true, &save_status,
        &changed));
    EXPECT_EQ(EPDFLayerSaveStatus_kSuccess, save_status);
    ASSERT_TRUE(EPDFBaidu_SaveLayerArtifactToPathEx(
        layer.get(), artifact_path.c_str(), &save_status, &changed));
    EXPECT_EQ(EPDFLayerSaveStatus_kSuccess, save_status);

    // Verify artifact reopening on original 2.024 GiB base still succeeds.
    const std::string artifact_bytes = ReadWholeFile(artifact_path);
    FPDF_FILEACCESS artifact_access = {};
    artifact_access.m_FileLen = artifact_bytes.size();
    artifact_access.m_Param = const_cast<char*>(artifact_bytes.data());
    artifact_access.m_GetBlock = [](void* param, unsigned long pos,
                                    unsigned char* buf,
                                    unsigned long size) -> int {
      memcpy(buf, static_cast<const char*>(param) + pos, size);
      return 1;
    };
    ScopedFPDFDocument reopened_artifact(EPDFLayer_OpenLayerArtifact(
        base, &artifact_access, nullptr, &open_status));
    ASSERT_TRUE(reopened_artifact);
    EXPECT_EQ(EPDFLayerOpenStatus_kSuccess, open_status);
    EXPECT_EQ(2, FPDF_GetPageCount(reopened_artifact.get()));
    reopened_artifact.reset();

    // Simulate a 32-bit /Prev reader by zeroing /Prev in the final trailer
    // (same byte length so all offsets remain unchanged) and opening directly.
    {
      int cfd = open(combined_path.c_str(), O_RDWR);
      ASSERT_GE(cfd, 0);
      const off_t total = lseek(cfd, 0, SEEK_END);
      const size_t scan_len = static_cast<size_t>(
          std::min<off_t>(total, static_cast<off_t>(delta_bytes.size() + 64)));
      const off_t scan_start = total - static_cast<off_t>(scan_len);
      std::string tail_buf(scan_len, '\0');
      ASSERT_EQ(static_cast<ssize_t>(scan_len),
                pread(cfd, tail_buf.data(), scan_len, scan_start));
      const size_t prev_pos = tail_buf.rfind("/Prev ");
      ASSERT_NE(prev_pos, std::string::npos);
      size_t num_start = prev_pos + 6;
      size_t num_end = num_start;
      while (num_end < tail_buf.size() &&
             tail_buf[num_end] >= '0' && tail_buf[num_end] <= '9') {
        tail_buf[num_end] = '0';
        ++num_end;
      }
      ASSERT_GT(num_end, num_start);
      ASSERT_TRUE(WriteAllAt(cfd, scan_start + static_cast<off_t>(num_start),
                             tail_buf.data() + num_start, num_end - num_start));
      close(cfd);
    }

    ScopedFPDFDocument sim_32bit_doc(
        FPDF_LoadDocument(combined_path.c_str(), nullptr));
    ASSERT_TRUE(sim_32bit_doc);
    EXPECT_EQ(2, FPDF_GetPageCount(sim_32bit_doc.get()));
    {
      ScopedFPDFPage p0(FPDF_LoadPage(sim_32bit_doc.get(), 0));
      ASSERT_TRUE(p0);
      EXPECT_EQ(1, FPDFPage_GetAnnotCount(p0.get()));
      EXPECT_TRUE(render_has_non_white(p0.get()));
      ScopedFPDFPage p1(FPDF_LoadPage(sim_32bit_doc.get(), 1));
      ASSERT_TRUE(p1);
      EXPECT_TRUE(render_has_non_white(p1.get()));
    }
    sim_32bit_doc.reset();
    layer.reset();
    EPDF_ReleaseBaseDocument(base);
  }

  // Part B: (2 GiB, 4 GiB] /Type/XRef + /ObjStm base at 2.2 GiB.
  {
    constexpr uint64_t kTailOffset = 2200000000ULL;
    const std::string base_path = tmp.Child("base_2g_xrefstm.pdf");
    const std::string delta_path = tmp.Child("delta_2g_xrefstm.bin");
    const std::string artifact_path = tmp.Child("artifact_2g_xrefstm.lyr");
    const std::string combined_path = tmp.Child("combined_2g_xrefstm.pdf");

    const char* kContent = "0 0 0 rg 50 50 300 300 re f\n";
    const size_t content_len = strlen(kContent);

    // Put object 4 (untouched page 1 dict) inside ObjStm 5.
    const std::string obj4_body =
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Contents 7 0 R >>";
    const std::string objstm_header = "4 0 ";
    const std::string objstm_data = objstm_header + obj4_body;

    std::string tail;
    const uint64_t off1 = kTailOffset + tail.size();
    tail += "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n";
    const uint64_t off2 = kTailOffset + tail.size();
    tail += "2 0 obj\n<< /Type /Pages /Kids [3 0 R 4 0 R] /Count 2 >>\nendobj\n";
    const uint64_t off3 = kTailOffset + tail.size();
    tail +=
        "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] "
        "/Contents 6 0 R >>\nendobj\n";
    const uint64_t off5 = kTailOffset + tail.size();
    tail += "5 0 obj\n<< /Type /ObjStm /N 1 /First " +
            std::to_string(objstm_header.size()) + " /Length " +
            std::to_string(objstm_data.size()) + " >>\nstream\n" + objstm_data +
            "\nendstream\nendobj\n";
    const uint64_t off6 = kTailOffset + tail.size();
    tail += "6 0 obj\n<< /Length " + std::to_string(content_len) +
            " >>\nstream\n" + kContent + "endstream\nendobj\n";
    const uint64_t off7 = kTailOffset + tail.size();
    tail += "7 0 obj\n<< /Length " + std::to_string(content_len) +
            " >>\nstream\n" + kContent + "endstream\nendobj\n";
    const uint64_t xref_offset = kTailOffset + tail.size();
    ASSERT_GT(xref_offset, 0x7fffffffULL);
    ASSERT_LT(xref_offset, 0xffffffffULL);

    // Build /Type/XRef/W[1 4 2]/Index[0 9] for objects 0..8.
    std::vector<uint8_t> xref_bytes;
    auto push_entry = [&](uint8_t type, uint32_t f2, uint16_t f3) {
      xref_bytes.push_back(type);
      append_be32(&xref_bytes, f2);
      AppendUint16BE(&xref_bytes, f3);
    };
    push_entry(0, 0, 65535);
    push_entry(1, static_cast<uint32_t>(off1), 0);
    push_entry(1, static_cast<uint32_t>(off2), 0);
    push_entry(1, static_cast<uint32_t>(off3), 0);
    push_entry(2, 5, 0);  // object 4 compressed in ObjStm 5 index 0
    push_entry(1, static_cast<uint32_t>(off5), 0);
    push_entry(1, static_cast<uint32_t>(off6), 0);
    push_entry(1, static_cast<uint32_t>(off7), 0);
    push_entry(1, static_cast<uint32_t>(xref_offset), 0);

    char hdr[256];
    snprintf(hdr, sizeof(hdr),
             "8 0 obj << /Type /XRef /Size 9 /Root 1 0 R /W [1 4 2] /Index "
             "[0 9] /Length %zu >>stream\r\n",
             xref_bytes.size());
    tail += hdr;
    tail.append(reinterpret_cast<const char*>(xref_bytes.data()),
                xref_bytes.size());
    tail += "\r\nendstream\r\nendobj\r\nstartxref\r\n" +
            std::to_string(xref_offset) + "\r\n%%EOF\r\n";
    const uint64_t file_size = kTailOffset + tail.size();

    int fd = open(base_path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0644);
    ASSERT_GE(fd, 0);
    static constexpr char kHeader[] = "%PDF-1.5\n%\xe2\xe3\xcf\xd3\n";
    ASSERT_TRUE(WriteAllAt(fd, 0, kHeader, sizeof(kHeader) - 1));
    ASSERT_TRUE(WriteAllAt(fd, static_cast<off_t>(kTailOffset), tail.data(),
                           tail.size()));
    close(fd);
    ASSERT_TRUE(CloneSparseLargePdf(base_path, combined_path, kTailOffset,
                                    file_size));

    EPDF_BASE_DOCUMENT base =
        EPDFBaidu_LoadBaseDocumentFromPath(base_path.c_str(), nullptr);
    ASSERT_TRUE(base);
    constexpr std::array<uint8_t, 32> kPresetShaB = {2};
    EPDF_SetBaseDocumentSha256(base, kPresetShaB.data());
    EPDFLayerOpenStatus open_status = EPDFLayerOpenStatus_kOpenFailed;
    ScopedFPDFDocument layer(
        EPDFLayer_OpenLayer(base, nullptr, nullptr, &open_status));
    ASSERT_TRUE(layer);
    EXPECT_EQ(2, FPDF_GetPageCount(layer.get()));

    ASSERT_TRUE(AddSquareAnnotationAndCommit(layer.get()));

    // Verify CPDF_Creator::object_offsets() excludes untouched base objects.
    auto check_stream_b = pdfium::MakeRetain<StringArchiveWriteStream>();
    std::map<uint32_t, FX_FILESIZE> emitted_offsets_b;
    {
      CPDF_Creator creator(CPDFDocumentFromFPDFDocument(layer.get()),
                           check_stream_b);
      ASSERT_TRUE(creator.Create(
          Mask<CPDF_Creator::CreateFlags>{
              CPDF_Creator::CreateFlags::kIncremental,
              CPDF_Creator::CreateFlags::kIncrementalAppendOnly},
          15));
      emitted_offsets_b = creator.object_offsets();
    }
    EXPECT_EQ(0u, emitted_offsets_b.count(4u));
    EXPECT_EQ(0u, emitted_offsets_b.count(5u));
    EXPECT_EQ(0u, emitted_offsets_b.count(7u));

    int save_status = -1;
    FPDF_BOOL changed = false;
    ASSERT_TRUE(EPDFBaidu_SaveLayerDeltaToPathEx(
        layer.get(), delta_path.c_str(), /*append=*/false, &save_status,
        &changed));
    EXPECT_EQ(EPDFLayerSaveStatus_kSuccess, save_status);
    ASSERT_TRUE(changed);
    const std::string delta_bytes = ReadWholeFile(delta_path);
    EXPECT_NE(delta_bytes.find("/Type/XRef/W[1 4 2]/Index[0 "),
              std::string::npos);
    EXPECT_EQ(delta_bytes.find("/Prev "), std::string::npos);

    // Verify compressed entry for object 4 (type=2, obj_num=5, obj_index=0).
    const size_t stream_tag = delta_bytes.rfind(">>stream\r\n");
    ASSERT_NE(stream_tag, std::string::npos);
    const size_t data_start = stream_tag + 10;
    ASSERT_GE(delta_bytes.size(), data_start + 5 * 7);
    const uint8_t* entry4 =
        reinterpret_cast<const uint8_t*>(delta_bytes.data() + data_start + 4 * 7);
    EXPECT_EQ(2u, entry4[0]);
    const uint32_t objstm_num = (static_cast<uint32_t>(entry4[1]) << 24) |
                                (static_cast<uint32_t>(entry4[2]) << 16) |
                                (static_cast<uint32_t>(entry4[3]) << 8) |
                                static_cast<uint32_t>(entry4[4]);
    const uint16_t objstm_idx =
        static_cast<uint16_t>((static_cast<uint16_t>(entry4[5]) << 8) | entry4[6]);
    EXPECT_EQ(5u, objstm_num);
    EXPECT_EQ(0u, objstm_idx);

    ASSERT_TRUE(EPDFBaidu_SaveLayerDeltaToPathEx(
        layer.get(), combined_path.c_str(), /*append=*/true, &save_status,
        &changed));
    EXPECT_EQ(EPDFLayerSaveStatus_kSuccess, save_status);
    ASSERT_TRUE(EPDFBaidu_SaveLayerArtifactToPathEx(
        layer.get(), artifact_path.c_str(), &save_status, &changed));
    EXPECT_EQ(EPDFLayerSaveStatus_kSuccess, save_status);

    // Reopen combined PDF directly (already has no /Prev!).
    ScopedFPDFDocument combined_doc(
        FPDF_LoadDocument(combined_path.c_str(), nullptr));
    ASSERT_TRUE(combined_doc);
    EXPECT_EQ(2, FPDF_GetPageCount(combined_doc.get()));
    {
      ScopedFPDFPage p0(FPDF_LoadPage(combined_doc.get(), 0));
      ASSERT_TRUE(p0);
      EXPECT_EQ(1, FPDFPage_GetAnnotCount(p0.get()));
      EXPECT_TRUE(render_has_non_white(p0.get()));
      ScopedFPDFPage p1(FPDF_LoadPage(combined_doc.get(), 1));
      ASSERT_TRUE(p1);
      EXPECT_TRUE(render_has_non_white(p1.get()));
    }
    combined_doc.reset();

    // Verify artifact reopening on original 2.2 GiB base still succeeds.
    const std::string artifact_bytes = ReadWholeFile(artifact_path);
    FPDF_FILEACCESS artifact_access = {};
    artifact_access.m_FileLen = artifact_bytes.size();
    artifact_access.m_Param = const_cast<char*>(artifact_bytes.data());
    artifact_access.m_GetBlock = [](void* param, unsigned long pos,
                                    unsigned char* buf,
                                    unsigned long size) -> int {
      memcpy(buf, static_cast<const char*>(param) + pos, size);
      return 1;
    };
    ScopedFPDFDocument reopened_artifact(EPDFLayer_OpenLayerArtifact(
        base, &artifact_access, nullptr, &open_status));
    ASSERT_TRUE(reopened_artifact);
    EXPECT_EQ(EPDFLayerOpenStatus_kSuccess, open_status);
    EXPECT_EQ(2, FPDF_GetPageCount(reopened_artifact.get()));
    reopened_artifact.reset();

    layer.reset();
    EPDF_ReleaseBaseDocument(base);
  }

  // Part C: Already-signed (2 GiB, 4 GiB] /Type/XRef base at 2.2 GiB must
  // preserve /Prev on non-signing incremental saves so signature revision
  // chains remain intact.
  {
    constexpr uint64_t kTailOffset = 2200000000ULL;
    const std::string base_path = tmp.Child("base_2g_signed_xrefstm.pdf");
    const std::string delta_path = tmp.Child("delta_2g_signed_xrefstm.bin");
    const std::string combined_path = tmp.Child("combined_2g_signed_xrefstm.pdf");

    const char* kContent = "0 0 0 rg 50 50 300 300 re f\n";
    const size_t content_len = strlen(kContent);

    std::string tail;
    const uint64_t off1 = kTailOffset + tail.size();
    tail +=
        "1 0 obj\n<< /Type /Catalog /Pages 2 0 R "
        "/AcroForm << /SigFlags 3 /Fields [6 0 R] >> >>\nendobj\n";
    const uint64_t off2 = kTailOffset + tail.size();
    tail += "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n";
    const uint64_t off3 = kTailOffset + tail.size();
    tail +=
        "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] "
        "/Contents 4 0 R >>\nendobj\n";
    const uint64_t off4 = kTailOffset + tail.size();
    tail += "4 0 obj\n<< /Length " + std::to_string(content_len) +
            " >>\nstream\n" + kContent + "endstream\nendobj\n";
    const uint64_t off6 = kTailOffset + tail.size();
    tail += "6 0 obj\n<< /FT /Sig /T (Sig1) /V 7 0 R >>\nendobj\n";
    const uint64_t off7 = kTailOffset + tail.size();
    tail +=
        "7 0 obj\n<< /Type /Sig /Filter /Adobe.PPKLite "
        "/SubFilter /adbe.pkcs7.detached /ByteRange [0 64 128 64] "
        "/Contents <01020304> >>\nendobj\n";
    const uint64_t xref_offset = kTailOffset + tail.size();
    ASSERT_GT(xref_offset, 0x7fffffffULL);
    ASSERT_LT(xref_offset, 0xffffffffULL);

    std::vector<uint8_t> xref_bytes;
    auto push_entry = [&](uint8_t type, uint32_t f2, uint16_t f3) {
      xref_bytes.push_back(type);
      append_be32(&xref_bytes, f2);
      AppendUint16BE(&xref_bytes, f3);
    };
    push_entry(0, 5, 65535);
    push_entry(1, static_cast<uint32_t>(off1), 0);
    push_entry(1, static_cast<uint32_t>(off2), 0);
    push_entry(1, static_cast<uint32_t>(off3), 0);
    push_entry(1, static_cast<uint32_t>(off4), 0);
    push_entry(0, 0, 0);
    push_entry(1, static_cast<uint32_t>(off6), 0);
    push_entry(1, static_cast<uint32_t>(off7), 0);
    push_entry(1, static_cast<uint32_t>(xref_offset), 0);

    char hdr[256];
    snprintf(hdr, sizeof(hdr),
             "8 0 obj << /Type /XRef /Size 9 /Root 1 0 R /W [1 4 2] /Index "
             "[0 9] /Length %zu >>stream\r\n",
             xref_bytes.size());
    tail += hdr;
    tail.append(reinterpret_cast<const char*>(xref_bytes.data()),
                xref_bytes.size());
    tail += "\r\nendstream\r\nendobj\r\nstartxref\r\n" +
            std::to_string(xref_offset) + "\r\n%%EOF\r\n";
    const uint64_t file_size = kTailOffset + tail.size();

    int fd = open(base_path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0644);
    ASSERT_GE(fd, 0);
    static constexpr char kHeader[] = "%PDF-1.5\n%\xe2\xe3\xcf\xd3\n";
    ASSERT_TRUE(WriteAllAt(fd, 0, kHeader, sizeof(kHeader) - 1));
    ASSERT_TRUE(WriteAllAt(fd, static_cast<off_t>(kTailOffset), tail.data(),
                           tail.size()));
    close(fd);
    ASSERT_TRUE(CloneSparseLargePdf(base_path, combined_path, kTailOffset,
                                    file_size));

    EPDF_BASE_DOCUMENT base =
        EPDFBaidu_LoadBaseDocumentFromPath(base_path.c_str(), nullptr);
    ASSERT_TRUE(base);
    EPDFLayerOpenStatus open_status = EPDFLayerOpenStatus_kOpenFailed;
    ScopedFPDFDocument layer(
        EPDFLayer_OpenLayer(base, nullptr, nullptr, &open_status));
    ASSERT_TRUE(layer);
    EXPECT_EQ(1, FPDF_GetPageCount(layer.get()));

    ASSERT_TRUE(AddSquareAnnotationAndCommit(layer.get()));

    int save_status = -1;
    FPDF_BOOL changed = false;
    ASSERT_TRUE(EPDFBaidu_SaveLayerDeltaToPathEx(
        layer.get(), delta_path.c_str(), /*append=*/false, &save_status,
        &changed));
    EXPECT_EQ(EPDFLayerSaveStatus_kSuccess, save_status);
    ASSERT_TRUE(changed);
    const std::string delta_bytes = ReadWholeFile(delta_path);
    EXPECT_NE(delta_bytes.find("/Type/XRef/W[0 4 2]/Index["),
              std::string::npos);
    EXPECT_NE(delta_bytes.find("/Prev " + std::to_string(xref_offset)),
              std::string::npos);

    ASSERT_TRUE(EPDFBaidu_SaveLayerDeltaToPathEx(
        layer.get(), combined_path.c_str(), /*append=*/true, &save_status,
        &changed));
    EXPECT_EQ(EPDFLayerSaveStatus_kSuccess, save_status);

    ScopedFPDFDocument combined_doc(
        FPDF_LoadDocument(combined_path.c_str(), nullptr));
    ASSERT_TRUE(combined_doc);
    EXPECT_EQ(1, FPDF_GetPageCount(combined_doc.get()));
    CPDF_Parser* combined_parser =
        CPDFDocumentFromFPDFDocument(combined_doc.get())->GetParser();
    ASSERT_TRUE(combined_parser);
    EXPECT_FALSE(combined_parser->xref_table_rebuilt());
    const auto& sections = combined_parser->GetCrossRefSections();
    ASSERT_EQ(2u, sections.size());
    EXPECT_EQ(static_cast<FX_FILESIZE>(xref_offset), sections[0].offset);
    EXPECT_EQ(static_cast<FX_FILESIZE>(xref_offset), sections[1].prev_offset);
    {
      ScopedFPDFPage p0(FPDF_LoadPage(combined_doc.get(), 0));
      ASSERT_TRUE(p0);
      EXPECT_EQ(1, FPDFPage_GetAnnotCount(p0.get()));
      EXPECT_TRUE(render_has_non_white(p0.get()));
    }
    combined_doc.reset();

    layer.reset();
    EPDF_ReleaseBaseDocument(base);
  }
}

TEST_F(EPDFBaiduLargeFileEmbedderTest,
       FourPointThreeGiBCumulativeAsciiXRefFor32BitXRefStreamViewers) {
  ScopedTempDir tmp;
  ASSERT_TRUE(tmp.IsValid());

  auto append_be48 = [](std::vector<uint8_t>* out, uint64_t v) {
    for (int shift = 40; shift >= 0; shift -= 8) {
      out->push_back(static_cast<uint8_t>((v >> shift) & 0xff));
    }
  };
  auto render_has_non_white = [](FPDF_PAGE page) -> bool {
    constexpr int kW = 64;
    constexpr int kH = 64;
    ScopedFPDFBitmap bmp(FPDFBitmap_Create(kW, kH, 0));
    if (!bmp) {
      return false;
    }
    FPDFBitmap_FillRect(bmp.get(), 0, 0, kW, kH, 0xffffffff);
    FPDF_RenderPageBitmap(bmp.get(), page, 0, 0, kW, kH, 0, 0);
    const uint8_t* buf =
        static_cast<const uint8_t*>(FPDFBitmap_GetBuffer(bmp.get()));
    const int stride = FPDFBitmap_GetStride(bmp.get());
    for (int y = 0; y < kH; ++y) {
      for (int x = 0; x < kW; ++x) {
        const size_t off = static_cast<size_t>(y) * stride + x * 4;
        if (buf[off] != 255 || buf[off + 1] != 255 || buf[off + 2] != 255) {
          return true;
        }
      }
    }
    return false;
  };
  auto overwrite_range_with_spaces = [](const std::string& path,
                                        uint64_t offset,
                                        size_t len) -> bool {
    int fd = open(path.c_str(), O_RDWR);
    if (fd < 0) {
      return false;
    }
    std::string spaces(len, ' ');
    const bool ok =
        WriteAllAt(fd, static_cast<off_t>(offset), spaces.data(), spaces.size());
    close(fd);
    return ok;
  };

  // Part A: Unsigned ~4.294955 GiB /Type/XRef/W[1 6 2] + /Type/ObjStm 2-page
  // sparse base, importing a 2-page donor PDF whose stream bytes cross 4 GiB.
  {
    constexpr uint64_t kTailOffset = 4294955000ULL;
    const std::string base_path = tmp.Child("base_4g_xrefstm.pdf");
    const std::string donor_path = tmp.Child("donor_cross_4g.pdf");
    const std::string delta_path = tmp.Child("delta_4g_xrefstm.bin");
    const std::string artifact_path = tmp.Child("artifact_4g_xrefstm.lyr");
    const std::string combined_path = tmp.Child("combined_4g_xrefstm.pdf");

    const char* kContent = "0 0 0 rg 50 50 300 300 re f\n";
    const size_t content_len = strlen(kContent);

    // Put object 4 (untouched page 1 dict) inside ObjStm 5.
    const std::string obj4_body =
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Contents 7 0 R >>";
    const std::string objstm_header = "4 0 ";
    const std::string objstm_data = objstm_header + obj4_body;

    std::string tail;
    const uint64_t off1 = kTailOffset + tail.size();
    tail += "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n";
    const uint64_t off2 = kTailOffset + tail.size();
    tail += "2 0 obj\n<< /Type /Pages /Kids [3 0 R 4 0 R] /Count 2 >>\nendobj\n";
    const uint64_t off3 = kTailOffset + tail.size();
    tail +=
        "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] "
        "/Contents 6 0 R >>\nendobj\n";
    const uint64_t off5 = kTailOffset + tail.size();
    tail += "5 0 obj\n<< /Type /ObjStm /N 1 /First " +
            std::to_string(objstm_header.size()) + " /Length " +
            std::to_string(objstm_data.size()) + " >>\nstream\n" + objstm_data +
            "\nendstream\nendobj\n";
    const uint64_t off6 = kTailOffset + tail.size();
    tail += "6 0 obj\n<< /Length " + std::to_string(content_len) +
            " >>\nstream\n" + kContent + "endstream\nendobj\n";
    const uint64_t off7 = kTailOffset + tail.size();
    tail += "7 0 obj\n<< /Length " + std::to_string(content_len) +
            " >>\nstream\n" + kContent + "endstream\nendobj\n";
    const uint64_t xref_offset = kTailOffset + tail.size();
    ASSERT_LT(xref_offset, 0xffffffffULL);

    // Build /Type/XRef/W[1 6 2]/Index[0 9] for objects 0..8.
    std::vector<uint8_t> xref_bytes;
    auto push_entry = [&](uint8_t type, uint64_t f2, uint16_t f3) {
      xref_bytes.push_back(type);
      append_be48(&xref_bytes, f2);
      AppendUint16BE(&xref_bytes, f3);
    };
    push_entry(0, 0, 65535);
    push_entry(1, off1, 0);
    push_entry(1, off2, 0);
    push_entry(1, off3, 0);
    push_entry(2, 5, 0);  // object 4 compressed in ObjStm 5 index 0
    push_entry(1, off5, 0);
    push_entry(1, off6, 0);
    push_entry(1, off7, 0);
    push_entry(1, xref_offset, 0);

    char hdr[256];
    snprintf(hdr, sizeof(hdr),
             "8 0 obj << /Type /XRef /Size 9 /Root 1 0 R /W [1 6 2] /Index "
             "[0 9] /Length %zu >>stream\r\n",
             xref_bytes.size());
    const size_t base_xref_hdr_len = strlen(hdr);
    tail += hdr;
    tail.append(reinterpret_cast<const char*>(xref_bytes.data()),
                xref_bytes.size());
    tail += "\r\nendstream\r\nendobj\r\nstartxref\r\n" +
            std::to_string(xref_offset) + "\r\n%%EOF\r\n";
    const uint64_t file_size = kTailOffset + tail.size();
    ASSERT_LT(file_size, 0xffffffffULL);

    int fd = open(base_path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0644);
    ASSERT_GE(fd, 0);
    static constexpr char kHeader[] = "%PDF-1.7\n%\xe2\xe3\xcf\xd3\n";
    ASSERT_TRUE(WriteAllAt(fd, 0, kHeader, sizeof(kHeader) - 1));
    ASSERT_TRUE(WriteAllAt(fd, static_cast<off_t>(kTailOffset), tail.data(),
                           tail.size()));
    close(fd);
    ASSERT_TRUE(CloneSparseLargePdf(base_path, combined_path, kTailOffset,
                                    file_size));

    // Create a 2-page donor PDF with ~32 KiB of harmless comment padding in
    // each page's content stream so importing pushes donor objects across 4 GiB.
    {
      std::string donor_content(kContent);
      donor_content += std::string(16 * 1024, ' ');
      donor_content += "\n0 0 0 rg 50 50 300 300 re f\n";
      std::string d;
      d += "%PDF-1.5\n%\xe2\xe3\xcf\xd3\n";
      const uint64_t do1 = d.size();
      d += "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n";
      const uint64_t do2 = d.size();
      d += "2 0 obj\n<< /Type /Pages /Kids [3 0 R 4 0 R] /Count 2 >>\nendobj\n";
      const uint64_t do3 = d.size();
      d +=
          "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] "
          "/Contents 5 0 R >>\nendobj\n";
      const uint64_t do4 = d.size();
      d +=
          "4 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] "
          "/Contents 6 0 R >>\nendobj\n";
      const uint64_t do5 = d.size();
      d += "5 0 obj\n<< /Length " + std::to_string(donor_content.size()) +
           " >>\nstream\n" + donor_content + "endstream\nendobj\n";
      const uint64_t do6 = d.size();
      d += "6 0 obj\n<< /Length " + std::to_string(donor_content.size()) +
           " >>\nstream\n" + donor_content + "endstream\nendobj\n";
      const uint64_t dxref = d.size();
      d += "xref\r\n0 7\r\n0000000000 65535 f\r\n";
      for (uint64_t off : {do1, do2, do3, do4, do5, do6}) {
        d += Format10Digit(off) + " 00000 n\r\n";
      }
      d += "trailer\r\n<< /Size 7 /Root 1 0 R >>\r\nstartxref\r\n" +
           std::to_string(dxref) + "\r\n%%EOF\r\n";
      int dfd = open(donor_path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0644);
      ASSERT_GE(dfd, 0);
      ASSERT_TRUE(WriteAllAt(dfd, 0, d.data(), d.size()));
      close(dfd);
    }

    EPDF_BASE_DOCUMENT base =
        EPDFBaidu_LoadBaseDocumentFromPath(base_path.c_str(), nullptr);
    ASSERT_TRUE(base);
    constexpr std::array<uint8_t, 32> kPresetShaA = {4};
    EPDF_SetBaseDocumentSha256(base, kPresetShaA.data());
    EPDFLayerOpenStatus open_status = EPDFLayerOpenStatus_kOpenFailed;
    ScopedFPDFDocument layer(
        EPDFLayer_OpenLayer(base, nullptr, nullptr, &open_status));
    ASSERT_TRUE(layer);
    EXPECT_EQ(2, FPDF_GetPageCount(layer.get()));

    ScopedFPDFDocument donor_doc(
        FPDF_LoadDocument(donor_path.c_str(), nullptr));
    ASSERT_TRUE(donor_doc);
    ASSERT_TRUE(EPDFBaidu_ImportPagesDetached(layer.get(), donor_doc.get(),
                                              nullptr, 0, /*index=*/0,
                                              nullptr));
    donor_doc.reset();
    EXPECT_EQ(4, FPDF_GetPageCount(layer.get()));

    // Verify CPDF_Creator::object_offsets() excludes untouched kNormal base
    // objects while materializing compressed object 4 and emitting ASCII xref.
    auto check_stream = pdfium::MakeRetain<StringArchiveWriteStream>();
    std::map<uint32_t, FX_FILESIZE> emitted_offsets;
    FX_FILESIZE creator_xref_start = 0;
    {
      CPDF_Creator creator(CPDFDocumentFromFPDFDocument(layer.get()),
                           check_stream);
      ASSERT_TRUE(creator.Create(
          Mask<CPDF_Creator::CreateFlags>{
              CPDF_Creator::CreateFlags::kIncremental,
              CPDF_Creator::CreateFlags::kIncrementalAppendOnly},
          17));
      emitted_offsets = creator.object_offsets();
      creator_xref_start = creator.xref_start();
    }
    EXPECT_GT(static_cast<uint64_t>(creator_xref_start), 0xffffffffULL);
    EXPECT_EQ(0u, emitted_offsets.count(3u));
    EXPECT_EQ(0u, emitted_offsets.count(6u));
    EXPECT_EQ(0u, emitted_offsets.count(7u));
    EXPECT_EQ(1u, emitted_offsets.count(4u));
    EXPECT_NE(check_stream->data().find("xref\r\n0 "), std::string::npos);
    EXPECT_EQ(check_stream->data().find("/Type/XRef"), std::string::npos);
    EXPECT_EQ(check_stream->data().find("/Prev "), std::string::npos);
    EXPECT_NE(check_stream->data().find(Format10Digit(off3) + " 00000 n\r\n"),
              std::string::npos);
    EXPECT_NE(check_stream->data().find(Format10Digit(off6) + " 00000 n\r\n"),
              std::string::npos);
    EXPECT_NE(check_stream->data().find(Format10Digit(off7) + " 00000 n\r\n"),
              std::string::npos);
    EXPECT_NE(check_stream->data().find(
                  Format10Digit(emitted_offsets[4u]) + " 00000 n\r\n"),
              std::string::npos);

    int save_status = -1;
    FPDF_BOOL changed = false;
    ASSERT_TRUE(EPDFBaidu_SaveLayerDeltaToPathEx(
        layer.get(), delta_path.c_str(), /*append=*/false, &save_status,
        &changed));
    EXPECT_EQ(EPDFLayerSaveStatus_kSuccess, save_status);
    ASSERT_TRUE(changed);
    const std::string delta_bytes = ReadWholeFile(delta_path);
    EXPECT_NE(delta_bytes.find("xref\r\n0 "), std::string::npos);
    EXPECT_EQ(delta_bytes.find("/Type/XRef"), std::string::npos);
    EXPECT_EQ(delta_bytes.find("/Prev "), std::string::npos);

    ASSERT_TRUE(EPDFBaidu_SaveLayerDeltaToPathEx(
        layer.get(), combined_path.c_str(), /*append=*/true, &save_status,
        &changed));
    EXPECT_EQ(EPDFLayerSaveStatus_kSuccess, save_status);
    ASSERT_TRUE(EPDFBaidu_SaveLayerArtifactToPathEx(
        layer.get(), artifact_path.c_str(), &save_status, &changed));
    EXPECT_EQ(EPDFLayerSaveStatus_kSuccess, save_status);

    // Corrupt the old base XRef stream header in combined_path to prove
    // standalone readers rely solely on the cumulative 10-digit ASCII xref.
    ASSERT_TRUE(overwrite_range_with_spaces(combined_path, xref_offset,
                                            base_xref_hdr_len));

    ScopedFPDFDocument combined_doc(
        FPDF_LoadDocument(combined_path.c_str(), nullptr));
    ASSERT_TRUE(combined_doc);
    EXPECT_EQ(4, FPDF_GetPageCount(combined_doc.get()));
    CPDF_Parser* combined_parser =
        CPDFDocumentFromFPDFDocument(combined_doc.get())->GetParser();
    ASSERT_TRUE(combined_parser);
    EXPECT_FALSE(combined_parser->xref_table_rebuilt());
    EXPECT_FALSE(combined_parser->IsXRefStream());
    EXPECT_EQ(1u, combined_parser->GetCrossRefSections().size());
    for (int i = 0; i < 4; ++i) {
      ScopedFPDFPage page(FPDF_LoadPage(combined_doc.get(), i));
      ASSERT_TRUE(page) << "page " << i;
      EXPECT_TRUE(render_has_non_white(page.get())) << "page " << i;
    }
    combined_doc.reset();

    // Verify artifact reopening over the original base still yields 4 pages.
    const std::string artifact_bytes = ReadWholeFile(artifact_path);
    FPDF_FILEACCESS artifact_access = {};
    artifact_access.m_FileLen = artifact_bytes.size();
    artifact_access.m_Param = const_cast<char*>(artifact_bytes.data());
    artifact_access.m_GetBlock = [](void* param, unsigned long pos,
                                    unsigned char* buf,
                                    unsigned long size) -> int {
      memcpy(buf, static_cast<const char*>(param) + pos, size);
      return 1;
    };
    ScopedFPDFDocument reopened_artifact(EPDFLayer_OpenLayerArtifact(
        base, &artifact_access, nullptr, &open_status));
    ASSERT_TRUE(reopened_artifact);
    EXPECT_EQ(EPDFLayerOpenStatus_kSuccess, open_status);
    EXPECT_EQ(4, FPDF_GetPageCount(reopened_artifact.get()));
    reopened_artifact.reset();

    layer.reset();
    EPDF_ReleaseBaseDocument(base);
  }

  // Part B: Already-signed ~4.294955 GiB /Type/XRef base edited across 4 GiB
  // must keep /Type/XRef/W[0 8 2] and /Prev so signature revision chains stay
  // intact.
  {
    constexpr uint64_t kTailOffset = 4294955000ULL;
    const std::string base_path = tmp.Child("base_4g_signed_xrefstm.pdf");
    const std::string delta_path = tmp.Child("delta_4g_signed_xrefstm.bin");
    const std::string combined_path =
        tmp.Child("combined_4g_signed_xrefstm.pdf");

    const char* kContent = "0 0 0 rg 50 50 300 300 re f\n";
    const size_t content_len = strlen(kContent);
    const std::string padding(16 * 1024, ' ');

    std::string tail;
    const uint64_t off1 = kTailOffset + tail.size();
    tail +=
        "1 0 obj\n<< /Type /Catalog /Pages 2 0 R "
        "/AcroForm << /SigFlags 3 /Fields [6 0 R] >> >>\nendobj\n";
    const uint64_t off2 = kTailOffset + tail.size();
    tail += "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n";
    const uint64_t off3 = kTailOffset + tail.size();
    tail +=
        "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] "
        "/Contents 4 0 R >>\nendobj\n";
    const uint64_t off4 = kTailOffset + tail.size();
    tail += "4 0 obj\n<< /Length " + std::to_string(content_len) +
            " >>\nstream\n" + kContent + "endstream\nendobj\n";
    const uint64_t off6 = kTailOffset + tail.size();
    tail += "6 0 obj\n<< /FT /Sig /T (Sig1) /V 7 0 R >>\nendobj\n";
    const uint64_t off7 = kTailOffset + tail.size();
    tail +=
        "7 0 obj\n<< /Type /Sig /Filter /Adobe.PPKLite "
        "/SubFilter /adbe.pkcs7.detached /ByteRange [0 64 128 64] "
        "/Contents <01020304> >>\nendobj\n";
    const uint64_t xref_offset = kTailOffset + tail.size();
    ASSERT_LT(xref_offset, 0xffffffffULL);

    std::vector<uint8_t> xref_bytes;
    auto push_entry = [&](uint8_t type, uint64_t f2, uint16_t f3) {
      xref_bytes.push_back(type);
      append_be48(&xref_bytes, f2);
      AppendUint16BE(&xref_bytes, f3);
    };
    push_entry(0, 5, 65535);
    push_entry(1, off1, 0);
    push_entry(1, off2, 0);
    push_entry(1, off3, 0);
    push_entry(1, off4, 0);
    push_entry(0, 0, 0);
    push_entry(1, off6, 0);
    push_entry(1, off7, 0);
    push_entry(1, xref_offset, 0);

    char hdr[256];
    snprintf(hdr, sizeof(hdr),
             "8 0 obj << /Type /XRef /Size 9 /Root 1 0 R /W [1 6 2] /Index "
             "[0 9] /Length %zu >>stream\r\n",
             xref_bytes.size());
    tail += hdr;
    tail.append(reinterpret_cast<const char*>(xref_bytes.data()),
                xref_bytes.size());
    tail += "\r\nendstream\r\nendobj\r\nstartxref\r\n" +
            std::to_string(xref_offset) + "\r\n%%EOF\r\n";
    const uint64_t file_size = kTailOffset + tail.size();
    ASSERT_LT(file_size, 0xffffffffULL);

    int fd = open(base_path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0644);
    ASSERT_GE(fd, 0);
    static constexpr char kHeader[] = "%PDF-1.7\n%\xe2\xe3\xcf\xd3\n";
    ASSERT_TRUE(WriteAllAt(fd, 0, kHeader, sizeof(kHeader) - 1));
    ASSERT_TRUE(WriteAllAt(fd, static_cast<off_t>(kTailOffset), tail.data(),
                           tail.size()));
    close(fd);
    ASSERT_TRUE(CloneSparseLargePdf(base_path, combined_path, kTailOffset,
                                    file_size));

    EPDF_BASE_DOCUMENT base =
        EPDFBaidu_LoadBaseDocumentFromPath(base_path.c_str(), nullptr);
    ASSERT_TRUE(base);
    constexpr std::array<uint8_t, 32> kPresetShaB = {5};
    EPDF_SetBaseDocumentSha256(base, kPresetShaB.data());
    EPDFLayerOpenStatus open_status = EPDFLayerOpenStatus_kOpenFailed;
    ScopedFPDFDocument layer(
        EPDFLayer_OpenLayer(base, nullptr, nullptr, &open_status));
    ASSERT_TRUE(layer);
    EXPECT_EQ(1, FPDF_GetPageCount(layer.get()));

    ASSERT_TRUE(EPDFLayer_BeginTransaction(layer.get()));
    {
      ScopedFPDFPage page(FPDF_LoadPage(layer.get(), 0));
      ASSERT_TRUE(page);
      FPDF_PAGEOBJECT rect = FPDFPageObj_CreateNewRect(10, 10, 50, 50);
      ASSERT_TRUE(rect);
      FPDFPage_InsertObject(page.get(), rect);
      ASSERT_TRUE(FPDFPage_GenerateContent(page.get()));
      // Ensure modified page content pushes delta past 4 GiB.
      CPDF_Document* cpdf_doc = CPDFDocumentFromFPDFDocument(layer.get());
      RetainPtr<CPDF_Dictionary> dict =
          cpdf_doc->NewIndirect<CPDF_Dictionary>();
      dict->SetNewFor<CPDF_String>("Pad", ByteString(padding.c_str()));
      RetainPtr<CPDF_Dictionary> page_dict =
          cpdf_doc->GetMutablePageDictionary(0);
      page_dict->SetNewFor<CPDF_Reference>("PadRef", cpdf_doc,
                                           dict->GetObjNum());
    }
    ASSERT_TRUE(EPDFLayer_CommitTransaction(layer.get()));

    int save_status = -1;
    FPDF_BOOL changed = false;
    ASSERT_TRUE(EPDFBaidu_SaveLayerDeltaToPathEx(
        layer.get(), delta_path.c_str(), /*append=*/false, &save_status,
        &changed));
    EXPECT_EQ(EPDFLayerSaveStatus_kSuccess, save_status);
    ASSERT_TRUE(changed);
    const std::string delta_bytes = ReadWholeFile(delta_path);
    EXPECT_NE(delta_bytes.find("/Type/XRef/W[0 8 2]/Index["),
              std::string::npos);
    EXPECT_NE(delta_bytes.find("/Prev " + std::to_string(xref_offset)),
              std::string::npos);

    ASSERT_TRUE(EPDFBaidu_SaveLayerDeltaToPathEx(
        layer.get(), combined_path.c_str(), /*append=*/true, &save_status,
        &changed));
    EXPECT_EQ(EPDFLayerSaveStatus_kSuccess, save_status);

    ScopedFPDFDocument combined_doc(
        FPDF_LoadDocument(combined_path.c_str(), nullptr));
    ASSERT_TRUE(combined_doc);
    EXPECT_EQ(1, FPDF_GetPageCount(combined_doc.get()));
    CPDF_Parser* combined_parser =
        CPDFDocumentFromFPDFDocument(combined_doc.get())->GetParser();
    ASSERT_TRUE(combined_parser);
    EXPECT_FALSE(combined_parser->xref_table_rebuilt());
    const auto& sections = combined_parser->GetCrossRefSections();
    ASSERT_EQ(2u, sections.size());
    EXPECT_EQ(static_cast<FX_FILESIZE>(xref_offset), sections[0].offset);
    EXPECT_EQ(static_cast<FX_FILESIZE>(xref_offset), sections[1].prev_offset);
    combined_doc.reset();

    layer.reset();
    EPDF_ReleaseBaseDocument(base);
  }
}

#endif  // defined(ARCH_CPU_64_BITS) && BUILDFLAG(IS_POSIX)
