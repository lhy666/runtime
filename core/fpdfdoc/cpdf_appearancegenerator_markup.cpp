// Copyright 2016 The PDFium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Original code copyright 2014 Foxit Software Inc. http://www.foxitsoftware.com

// EmbedPDF: the appearance generator's text markup: highlight, underline,
// squiggly and strike-out.
//
// See docs/embedpdf/fork-ledger.md, rule own-appearance-generator. EmbedPDF's
// changes are Copyright 2026 CloudPDF LTD.

#include <algorithm>
#include <cmath>
#include <optional>
#include <sstream>
#include <utility>

#include "constants/annotation_common.h"
#include "core/fxcrt/stream_write_utils.h"
#include "core/fpdfapi/parser/cpdf_array.h"
#include "core/fpdfapi/parser/cpdf_dictionary.h"
#include "core/fpdfdoc/cpdf_annot.h"
#include "core/fpdfdoc/cpdf_appearancegenerator_internal.h"
#include "core/fxcrt/fx_string_wrappers.h"

using appearance_generator::APGenerationTarget;
using appearance_generator::CrossProduct;
using appearance_generator::DotProduct;
using appearance_generator::GenerateAndSetAPDict;
// EmbedPDF(baidu-annot-appearance): use GenerateAPDict with bbox_override.
using appearance_generator::GenerateAPDict;
using appearance_generator::GenerateExtGStateDict;
using appearance_generator::GenerateResourcesDict;
using appearance_generator::GetColorStringWithDefault;
using appearance_generator::IsAxisAlignedZigZag;
using appearance_generator::IsFinitePoint;
using appearance_generator::kGSDictName;
using appearance_generator::MarkupQuad;
using appearance_generator::Midpoint;
using appearance_generator::PaintOperation;
using appearance_generator::ReadMarkupQuad;
using appearance_generator::UnitVector;
using appearance_generator::VectorLength;

namespace {

constexpr float kMarkupQuadTolerance = 1e-4f;

// EmbedPDF(baidu-annot-appearance): proportional descender-clearing metrics
// and cubic Bezier wave helpers matching Acrobat/SDK visual parity.
struct MarkupQuadLayout {
  MarkupQuad quad;
  CFX_PointF normal;     // downward unit vector from upper to lower edge
  CFX_PointF direction;  // unit vector along lower baseline edge
  float lw = 1.0f;
  float amp = 1.0f;
  float half = 2.0f;
  int segments = 1;
};

MarkupQuad FallbackQuadFromRect(const CFX_FloatRect& rect) {
  return {{rect.left, rect.top},
          {rect.right, rect.top},
          {rect.left, rect.bottom},
          {rect.right, rect.bottom}};
}

std::optional<MarkupQuadLayout> LayoutMarkupQuad(const MarkupQuad& quad) {
  const CFX_PointF down = quad.lower_start - quad.upper_start;
  const CFX_PointF w_vec = quad.lower_end - quad.lower_start;
  const float ink_height = VectorLength(down);
  const float baseline_length = VectorLength(w_vec);
  if (baseline_length <= 0.0f || ink_height <= 0.0f) {
    return std::nullopt;
  }
  MarkupQuadLayout layout;
  layout.quad = quad;
  layout.normal = UnitVector(down);
  layout.direction = UnitVector(w_vec);
  layout.lw = std::clamp(ink_height * 0.06f, 0.75f, 2.5f);
  layout.amp = std::clamp(ink_height * 0.08f, 1.0f, 2.0f);
  layout.half = std::max(2.0f, layout.amp * 1.5f);
  layout.segments = std::max(
      1, static_cast<int>(std::floor((baseline_length + 0.5f) / layout.half)));
  return layout;
}

void ExpandBoundsWithQuad(const MarkupQuad& quad, CFX_FloatRect* bounds) {
  bounds->UpdateRect(quad.upper_start);
  bounds->UpdateRect(quad.upper_end);
  bounds->UpdateRect(quad.lower_start);
  bounds->UpdateRect(quad.lower_end);
}

void EmitCubicSquiggle(fxcrt::ostringstream& stream,
                       const MarkupQuadLayout& layout,
                       CFX_FloatRect* envelope) {
  const float center_offset = layout.lw + 0.5f * layout.amp;
  const CFX_PointF start =
      layout.quad.lower_start + center_offset * layout.normal;
  const CFX_PointF wave_normal(-layout.normal.x, -layout.normal.y);
  auto at = [&](float dist, float off) {
    return start + dist * layout.direction + off * wave_normal;
  };
  WriteFloat(stream, layout.lw) << " w ";
  WritePoint(stream, start) << " m ";
  for (int index = 0; index < layout.segments; ++index) {
    const float sign = (index % 2 == 0) ? 1.0f : -1.0f;
    const CFX_PointF seg_start = at(index * layout.half, 0.0f);
    const CFX_PointF peak = at(index * layout.half + layout.half * 0.5f,
                               sign * layout.amp);
    const CFX_PointF seg_end = at((index + 1) * layout.half, 0.0f);
    const CFX_PointF ctrl1 = seg_start + (2.0f / 3.0f) * (peak - seg_start);
    const CFX_PointF ctrl2 = seg_end + (2.0f / 3.0f) * (peak - seg_end);
    WritePoint(stream, ctrl1) << " ";
    WritePoint(stream, ctrl2) << " ";
    WritePoint(stream, seg_end) << " c ";
  }
  stream << "S\n";

  const float half_lw = layout.lw * 0.5f;
  const float wave_end = layout.segments * layout.half;
  const float cap_along =
      half_lw * (layout.amp / std::hypot(layout.amp, layout.half * 0.5f));
  const float min_off = 0.5f * layout.lw;
  const float max_off =
      layout.lw + (layout.segments >= 2 ? layout.amp : 0.5f * layout.amp) +
      half_lw;
  for (float along : {-cap_along, wave_end + cap_along}) {
    for (float off : {min_off, max_off}) {
      envelope->UpdateRect(layout.quad.lower_start + along * layout.direction +
                           off * layout.normal);
    }
  }
}

}  // namespace

namespace appearance_generator {

std::optional<MarkupQuad> ReadMarkupQuad(const CPDF_Array* array,
                                         size_t index) {
  const size_t offset = index * 8;
  MarkupQuad quad = {
      {array->GetFloatAt(offset), array->GetFloatAt(offset + 1)},
      {array->GetFloatAt(offset + 2), array->GetFloatAt(offset + 3)},
      {array->GetFloatAt(offset + 4), array->GetFloatAt(offset + 5)},
      {array->GetFloatAt(offset + 6), array->GetFloatAt(offset + 7)}};
  if (!IsFinitePoint(quad.upper_start) || !IsFinitePoint(quad.upper_end) ||
      !IsFinitePoint(quad.lower_start) || !IsFinitePoint(quad.lower_end)) {
    return std::nullopt;
  }

  const CFX_PointF upper_edge = quad.upper_end - quad.upper_start;
  const CFX_PointF lower_edge = quad.lower_end - quad.lower_start;
  const CFX_PointF start_edge = quad.lower_start - quad.upper_start;
  const CFX_PointF end_edge = quad.lower_end - quad.upper_end;
  const float upper_length = VectorLength(upper_edge);
  const float lower_length = VectorLength(lower_edge);
  const float start_length = VectorLength(start_edge);
  const float end_length = VectorLength(end_edge);
  if (!std::isfinite(upper_length) || !std::isfinite(lower_length) ||
      !std::isfinite(start_length) || !std::isfinite(end_length) ||
      upper_length <= kMarkupQuadTolerance ||
      lower_length <= kMarkupQuadTolerance ||
      start_length <= kMarkupQuadTolerance ||
      end_length <= kMarkupQuadTolerance) {
    return std::nullopt;
  }

  // The PDF text-markup order is upper-start, upper-end, lower-start,
  // lower-end. Reject crossed and reversed producer data before interpreting
  // those pairs as a local frame.
  const float horizontal_alignment = DotProduct(upper_edge, lower_edge);
  const float vertical_alignment = DotProduct(start_edge, end_edge);
  if (!std::isfinite(horizontal_alignment) ||
      !std::isfinite(vertical_alignment) || horizontal_alignment <= 0.0f ||
      vertical_alignment <= 0.0f) {
    return std::nullopt;
  }
  const float start_area = CrossProduct(upper_edge, start_edge);
  const float end_area = CrossProduct(lower_edge, end_edge);
  if (!std::isfinite(start_area) || !std::isfinite(end_area) ||
      std::signbit(start_area) != std::signbit(end_area) ||
      std::abs(start_area) <=
          kMarkupQuadTolerance * upper_length * start_length ||
      std::abs(end_area) <= kMarkupQuadTolerance * lower_length * end_length) {
    return std::nullopt;
  }
  return quad;
}

bool IsAxisAlignedZigZag(const MarkupQuad& quad) {
  const float scale =
      std::max({1.0f, VectorLength(quad.upper_end - quad.upper_start),
                VectorLength(quad.lower_end - quad.lower_start),
                VectorLength(quad.lower_start - quad.upper_start),
                VectorLength(quad.lower_end - quad.upper_end)});
  const float tolerance = kMarkupQuadTolerance * scale;
  return std::abs(quad.upper_start.y - quad.upper_end.y) <= tolerance &&
         std::abs(quad.lower_start.y - quad.lower_end.y) <= tolerance &&
         std::abs(quad.upper_start.x - quad.lower_start.x) <= tolerance &&
         std::abs(quad.upper_end.x - quad.lower_end.x) <= tolerance;
}

bool GenerateHighlightAP(APGenerationTarget* target,
                         CPDF_Dictionary* annot_dict,
                         const ByteString& blend_name) {
  fxcrt::ostringstream app_stream;
  app_stream << "/" << kGSDictName << " gs ";

  app_stream << GetColorStringWithDefault(
      annot_dict->GetArrayFor(pdfium::annotation::kC).Get(),
      CFX_Color::MakeRGB(1, 1, 0), PaintOperation::kFill);

  RetainPtr<const CPDF_Array> quad_points_array =
      annot_dict->GetArrayFor("QuadPoints");
  if (quad_points_array) {
    const size_t quad_point_count =
        CPDF_Annot::QuadPointCount(quad_points_array.Get());
    for (size_t i = 0; i < quad_point_count; ++i) {
      const std::optional<MarkupQuad> quad =
          ReadMarkupQuad(quad_points_array.Get(), i);
      if (quad && !IsAxisAlignedZigZag(*quad)) {
        WritePoint(app_stream, quad->upper_start) << " m ";
        WritePoint(app_stream, quad->upper_end) << " l ";
        WritePoint(app_stream, quad->lower_end) << " l ";
        WritePoint(app_stream, quad->lower_start) << " l h f\n";
        continue;
      }

      CFX_FloatRect rect = CPDF_Annot::RectFromQuadPoints(annot_dict, i);
      rect.Normalize();

      app_stream << rect.left << " " << rect.top << " m " << rect.right << " "
                 << rect.top << " l " << rect.right << " " << rect.bottom
                 << " l " << rect.left << " " << rect.bottom << " l h f\n";
    }
  }

  auto gs_dict = GenerateExtGStateDict(*annot_dict, blend_name);
  auto resources_dict =
      GenerateResourcesDict(target->doc, std::move(gs_dict), nullptr);
  GenerateAndSetAPDict(target, annot_dict, &app_stream,
                       std::move(resources_dict),
                       true /*IsTextMarkupAnnotation*/);

  return true;
}

bool GenerateUnderlineAP(APGenerationTarget* target,
                         CPDF_Dictionary* annot_dict,
                         const ByteString& blend_name) {
  fxcrt::ostringstream app_stream;
  app_stream << "/" << kGSDictName << " gs ";

  app_stream << GetColorStringWithDefault(
      annot_dict->GetArrayFor(pdfium::annotation::kC).Get(),
      CFX_Color::MakeRGB(0, 0, 0), PaintOperation::kStroke);

  // EmbedPDF(baidu-annot-appearance): descender-clearing proportional
  // underline stroke + expanded /BBox and /Rect envelope.
  CFX_FloatRect envelope;
  bool has_envelope = false;
  RetainPtr<const CPDF_Array> quad_points_array =
      annot_dict->GetArrayFor("QuadPoints");
  if (quad_points_array) {
    const size_t quad_point_count =
        CPDF_Annot::QuadPointCount(quad_points_array.Get());
    for (size_t i = 0; i < quad_point_count; ++i) {
      std::optional<MarkupQuad> quad = ReadMarkupQuad(quad_points_array.Get(), i);
      MarkupQuad effective_quad = [&]() {
        if (quad && !IsAxisAlignedZigZag(*quad)) {
          return *quad;
        }
        CFX_FloatRect rect = CPDF_Annot::RectFromQuadPoints(annot_dict, i);
        rect.Normalize();
        return FallbackQuadFromRect(rect);
      }();
      if (!has_envelope) {
        envelope = CFX_FloatRect(effective_quad.lower_start.x,
                                 effective_quad.lower_start.y,
                                 effective_quad.lower_start.x,
                                 effective_quad.lower_start.y);
        has_envelope = true;
      }
      ExpandBoundsWithQuad(effective_quad, &envelope);
      const std::optional<MarkupQuadLayout> layout =
          LayoutMarkupQuad(effective_quad);
      if (!layout) {
        continue;
      }
      const CFX_PointF start =
          effective_quad.lower_start + layout->lw * layout->normal;
      const CFX_PointF end =
          effective_quad.lower_end + layout->lw * layout->normal;
      WriteFloat(app_stream, layout->lw) << " w ";
      WritePoint(app_stream, start) << " m ";
      WritePoint(app_stream, end) << " l S\n";
      for (const CFX_PointF& corner :
           {effective_quad.lower_start, effective_quad.lower_end}) {
        envelope.UpdateRect(corner + (0.5f * layout->lw) * layout->normal);
        envelope.UpdateRect(corner + (1.5f * layout->lw) * layout->normal);
      }
    }
  }

  auto gs_dict = GenerateExtGStateDict(*annot_dict, blend_name);
  auto resources_dict =
      GenerateResourcesDict(target->doc, std::move(gs_dict), nullptr);
  // EmbedPDF(baidu-annot-appearance): persist stroke envelope /Rect and /BBox.
  if (has_envelope && target->IsPersistent()) {
    annot_dict->SetRectFor(pdfium::annotation::kRect, envelope);
  }
  GenerateAPDict(target, annot_dict, &app_stream, std::move(resources_dict),
                 true /*IsTextMarkupAnnotation*/, CFX_Matrix(),
                 has_envelope ? envelope : CFX_FloatRect());
  return true;
}

bool GenerateSquigglyAP(APGenerationTarget* target,
                        CPDF_Dictionary* annot_dict,
                        const ByteString& blend_name) {
  fxcrt::ostringstream app_stream;
  app_stream << "/" << kGSDictName << " gs ";

  app_stream << GetColorStringWithDefault(
      annot_dict->GetArrayFor(pdfium::annotation::kC).Get(),
      CFX_Color::MakeRGB(0, 0, 0), PaintOperation::kStroke);

  // EmbedPDF(baidu-annot-appearance): proportional smooth cubic Bezier
  // squiggly wave outside glyph descenders + expanded /BBox and /Rect.
  CFX_FloatRect envelope;
  bool has_envelope = false;
  RetainPtr<const CPDF_Array> quad_points_array =
      annot_dict->GetArrayFor("QuadPoints");
  if (quad_points_array) {
    const size_t quad_point_count =
        CPDF_Annot::QuadPointCount(quad_points_array.Get());
    for (size_t i = 0; i < quad_point_count; ++i) {
      std::optional<MarkupQuad> quad = ReadMarkupQuad(quad_points_array.Get(), i);
      MarkupQuad effective_quad = [&]() {
        if (quad && !IsAxisAlignedZigZag(*quad)) {
          return *quad;
        }
        CFX_FloatRect rect = CPDF_Annot::RectFromQuadPoints(annot_dict, i);
        rect.Normalize();
        return FallbackQuadFromRect(rect);
      }();
      if (!has_envelope) {
        envelope = CFX_FloatRect(effective_quad.lower_start.x,
                                 effective_quad.lower_start.y,
                                 effective_quad.lower_start.x,
                                 effective_quad.lower_start.y);
        has_envelope = true;
      }
      ExpandBoundsWithQuad(effective_quad, &envelope);
      const std::optional<MarkupQuadLayout> layout =
          LayoutMarkupQuad(effective_quad);
      if (!layout) {
        continue;
      }
      EmitCubicSquiggle(app_stream, *layout, &envelope);
    }
  }

  auto gs_dict = GenerateExtGStateDict(*annot_dict, blend_name);
  auto resources_dict =
      GenerateResourcesDict(target->doc, std::move(gs_dict), nullptr);
  // EmbedPDF(baidu-annot-appearance): persist squiggly envelope /Rect & /BBox.
  if (has_envelope && target->IsPersistent()) {
    annot_dict->SetRectFor(pdfium::annotation::kRect, envelope);
  }
  GenerateAPDict(target, annot_dict, &app_stream, std::move(resources_dict),
                 true /*IsTextMarkupAnnotation*/, CFX_Matrix(),
                 has_envelope ? envelope : CFX_FloatRect());
  return true;
}

bool GenerateStrikeOutAP(APGenerationTarget* target,
                         CPDF_Dictionary* annot_dict,
                         const ByteString& blend_name) {
  fxcrt::ostringstream app_stream;
  app_stream << "/" << kGSDictName << " gs ";

  app_stream << GetColorStringWithDefault(
      annot_dict->GetArrayFor(pdfium::annotation::kC).Get(),
      CFX_Color::MakeRGB(0, 0, 0), PaintOperation::kStroke);

  RetainPtr<const CPDF_Array> quad_points_array =
      annot_dict->GetArrayFor("QuadPoints");
  if (quad_points_array) {
    const size_t quad_point_count =
        CPDF_Annot::QuadPointCount(quad_points_array.Get());
    for (size_t i = 0; i < quad_point_count; ++i) {
      const std::optional<MarkupQuad> quad =
          ReadMarkupQuad(quad_points_array.Get(), i);
      if (quad && !IsAxisAlignedZigZag(*quad)) {
        static constexpr int kLineWidth = 1;
        app_stream << kLineWidth << " w ";
        WritePoint(app_stream, Midpoint(quad->upper_start, quad->lower_start))
            << " m ";
        WritePoint(app_stream, Midpoint(quad->upper_end, quad->lower_end))
            << " l S\n";
        continue;
      }

      CFX_FloatRect rect = CPDF_Annot::RectFromQuadPoints(annot_dict, i);
      rect.Normalize();

      float y = (rect.top + rect.bottom) / 2;
      static constexpr int kLineWidth = 1;
      app_stream << kLineWidth << " w " << rect.left << " " << y << " m "
                 << rect.right << " " << y << " l S\n";
    }
  }

  auto gs_dict = GenerateExtGStateDict(*annot_dict, blend_name);
  auto resources_dict =
      GenerateResourcesDict(target->doc, std::move(gs_dict), nullptr);
  GenerateAndSetAPDict(target, annot_dict, &app_stream,
                       std::move(resources_dict),
                       true /*IsTextMarkupAnnotation*/);
  return true;
}

}  // namespace appearance_generator
