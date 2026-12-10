// Copyright 2026 Baidu Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "public/epdf_baidu_annot.h"

#include <algorithm>
#include <optional>
#include <utility>

#include "constants/annotation_common.h"
#include "core/fpdfapi/page/cpdf_annotcontext.h"
#include "core/fpdfapi/page/cpdf_form.h"
#include "core/fpdfapi/page/cpdf_page.h"
#include "core/fpdfapi/parser/cpdf_dictionary.h"
#include "core/fpdfapi/parser/cpdf_document.h"
#include "core/fpdfapi/parser/cpdf_document_view_scope.h"
#include "core/fpdfapi/parser/cpdf_name.h"
#include "core/fpdfapi/parser/cpdf_number.h"
#include "core/fpdfapi/parser/cpdf_reference.h"
#include "core/fpdfapi/parser/cpdf_stream.h"
#include "core/fpdfapi/parser/cpdf_stream_acc.h"
#include "core/fpdfdoc/cpdf_annot.h"
#include "core/fpdfdoc/cpdf_appearancegenerator.h"
#include "core/fpdfdoc/cpdf_embed_metadata.h"
#include "core/fxcrt/bytestring.h"
#include "core/fxcrt/compiler_specific.h"
#include "core/fxcrt/retain_ptr.h"
#include "core/fxcrt/span.h"
#include "fpdfsdk/cpdfsdk_helpers.h"
#include "fpdfsdk/epdf_owned_buffer.h"
#include "fpdfsdk/epdf_wrapped_appearance.h"
#include "public/epdf_annot.h"

FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_FreeTextGenerateAndFit(FPDF_ANNOTATION annot,
                                 FPDF_BOOL fit_height,
                                 float trim_floor_height) {
  CPDF_AnnotContext* ctx = CPDFAnnotContextFromFPDFAnnotation(annot);
  if (!ctx || FPDFAnnot_GetSubtype(annot) != FPDF_ANNOT_FREETEXT) {
    return false;
  }
  IPDF_Page* page = ctx->GetPage();
  CPDF_Document* doc = page ? page->GetDocument() : nullptr;
  if (!doc) {
    return false;
  }
  CPDF_DocumentViewScope view_scope(doc);
  RetainPtr<CPDF_Dictionary> dict = ctx->GetMutableAnnotDict();
  if (!dict) {
    return false;
  }
  float unused_height = 0.0f;
  const bool ok = CPDF_AppearanceGenerator::GenerateFreeTextAPAndFit(
      doc, dict.Get(), fit_height != 0, trim_floor_height, &unused_height);
  if (ok && ctx->HasForm()) {
    RetainPtr<CPDF_Dictionary> ap = dict->GetMutableDictFor(pdfium::annotation::kAP);
    RetainPtr<CPDF_Stream> normal = ap ? ap->GetMutableStreamFor("N") : nullptr;
    if (normal) {
      ctx->SetForm(std::move(normal));
    }
  }
  return ok ? 1 : 0;
}

FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_AnnotSetOpacity(FPDF_ANNOTATION annot, float opacity) {
  CPDF_AnnotContext* ctx = CPDFAnnotContextFromFPDFAnnotation(annot);
  if (!ctx || !(opacity >= 0.0f && opacity <= 1.0f)) {
    return false;
  }
  IPDF_Page* page = ctx->GetPage();
  CPDF_Document* doc = page ? page->GetDocument() : nullptr;
  if (!doc) {
    return false;
  }
  CPDF_DocumentViewScope view_scope(doc);
  RetainPtr<CPDF_Dictionary> dict = ctx->GetMutableAnnotDict();
  if (!dict) {
    return false;
  }

  const float painted_opacity = EpdfGetAnnotOpacity(dict.Get());
  if (!EPDFAnnot_SetOpacity(annot, opacity)) {
    return false;
  }

  RetainPtr<CPDF_Dictionary> ap_dict =
      dict->GetMutableDictFor(pdfium::annotation::kAP);
  RetainPtr<CPDF_Stream> ap =
      ap_dict ? ap_dict->GetMutableStreamFor("N") : nullptr;
  if (!ap) {
    return true;
  }

  RetainPtr<CPDF_Stream> base_form;
  if (std::optional<EpdfOpacityLayer> layer =
          EpdfFindOpacityLayer(ap.Get(), painted_opacity)) {
    base_form = pdfium::WrapRetain(const_cast<CPDF_Stream*>(layer->form.Get()));
  } else {
    base_form = ap;
  }

  RetainPtr<CPDF_Object> base_clone = base_form->CloneForHolder(doc);
  RetainPtr<CPDF_Stream> detached_base(
      base_clone ? base_clone->AsMutableStream() : nullptr);
  if (!detached_base) {
    return false;
  }
  if (opacity < 1.0f) {
    RetainPtr<CPDF_Dictionary> base_dict = detached_base->GetMutableDict();
    if (base_dict && !base_dict->KeyExist("Group")) {
      base_dict->SetNewFor<CPDF_Dictionary>("Group")
          ->SetNewFor<CPDF_Name>("S", "Transparency");
    }
  }
  doc->AddIndirectObject(detached_base);

  RetainPtr<CPDF_Stream> final_ap = detached_base;
  if (opacity < 1.0f) {
    final_ap = EpdfNewOpacityLayer(doc, detached_base.Get(), opacity);
    if (!final_ap) {
      return false;
    }
    doc->AddIndirectObject(final_ap);
  }

  ap_dict->SetNewFor<CPDF_Reference>("N", doc, final_ap->GetObjNum());
  if (ctx->HasForm()) {
    ctx->SetForm(std::move(final_ap));
  }
  return true;
}

FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_AnnotSetBinaryStreamMeta(FPDF_ANNOTATION annot,
                                   FPDF_BYTESTRING key,
                                   const void* data,
                                   unsigned long size) {
  CPDF_AnnotContext* ctx = CPDFAnnotContextFromFPDFAnnotation(annot);
  if (!ctx || !key || !*key) {
    return false;
  }
  IPDF_Page* page = ctx->GetPage();
  CPDF_Document* doc = page ? page->GetDocument() : nullptr;
  if (!doc) {
    return false;
  }
  CPDF_DocumentViewScope view_scope(doc);
  RetainPtr<CPDF_Dictionary> dict = ctx->GetMutableAnnotDict();
  if (!dict) {
    return false;
  }

  const ByteString key_str(key);
  if (!data || size == 0) {
    fpdfdoc::RemoveEmbedMetadataKey(dict.Get(), key_str.AsStringView());
    return true;
  }

  // SAFETY: required from caller.
  auto bytes = UNSAFE_BUFFERS(
      pdfium::span(static_cast<const uint8_t*>(data), static_cast<size_t>(size)));
  RetainPtr<CPDF_Stream> stream = doc->NewIndirect<CPDF_Stream>(bytes);
  if (!stream) {
    return false;
  }
  RetainPtr<CPDF_Dictionary> meta =
      dict->GetOrCreateDictFor(fpdfdoc::kEmbedMetadataKey);
  meta->SetNewFor<CPDF_Reference>(key_str, doc, stream->GetObjNum());
  return true;
}

FPDF_EXPORT void* FPDF_CALLCONV
EPDFBaidu_AnnotGetBinaryStreamMetaToOwnedBuffer(FPDF_ANNOTATION annot,
                                                FPDF_BYTESTRING key,
                                                unsigned long* out_size) {
  if (out_size) {
    *out_size = 0;
  }
  CPDF_AnnotContext* ctx = CPDFAnnotContextFromFPDFAnnotation(annot);
  if (!ctx || !key || !*key || !out_size) {
    return nullptr;
  }
  IPDF_Page* page = ctx->GetPage();
  CPDF_Document* doc = page ? page->GetDocument() : nullptr;
  if (!doc) {
    return nullptr;
  }
  CPDF_DocumentViewScope view_scope(doc);
  const CPDF_Dictionary* dict = ctx->GetAnnotDict();
  RetainPtr<const CPDF_Dictionary> meta = fpdfdoc::GetEmbedMetadata(dict);
  if (!meta) {
    return nullptr;
  }
  RetainPtr<const CPDF_Stream> stream = meta->GetStreamFor(key);
  if (!stream) {
    return nullptr;
  }
  auto acc = pdfium::MakeRetain<CPDF_StreamAcc>(std::move(stream));
  acc->LoadAllDataFiltered();
  return epdf::CopyToOwnedBuffer(acc->GetSpan(), out_size);
}

FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_RedactGenerateAppearance(FPDF_ANNOTATION annot) {
  CPDF_AnnotContext* ctx = CPDFAnnotContextFromFPDFAnnotation(annot);
  if (!ctx || FPDFAnnot_GetSubtype(annot) != FPDF_ANNOT_REDACT) {
    return false;
  }
  IPDF_Page* page = ctx->GetPage();
  CPDF_Document* doc = page ? page->GetDocument() : nullptr;
  if (!doc) {
    return false;
  }
  CPDF_DocumentViewScope view_scope(doc);
  RetainPtr<CPDF_Dictionary> dict = ctx->GetMutableAnnotDict();
  if (!dict) {
    return false;
  }
  return CPDF_AppearanceGenerator::GenerateAnnotAP(
             doc, dict.Get(), CPDF_Annot::Subtype::REDACT)
             ? 1
             : 0;
}
