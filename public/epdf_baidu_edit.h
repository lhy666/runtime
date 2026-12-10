// Copyright 2026 Baidu Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef PUBLIC_EPDF_BAIDU_EDIT_H_
#define PUBLIC_EPDF_BAIDU_EDIT_H_

#include <stddef.h>
#include <stdint.h>

// NOLINTNEXTLINE(build/include)
#include "fpdfview.h"

#ifdef __cplusplus
extern "C" {
#endif  // __cplusplus

// Baidu Extension API: deep Form XObject in-place editing, text object state,
// and direct font glyph/outline inspection without scratch PDFs.

// Insert |page_object| into |form_object| at 0-based |index| (clamped to
// [0, count] when index >= 0; -1 appends at end). Takes ownership of
// |page_object| on success and marks |form_object| and its form stream dirty.
FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_FormObjInsertObjectAtIndex(FPDF_PAGEOBJECT form_object,
                                     FPDF_PAGEOBJECT page_object,
                                     int index);

// Marks |form_object| and its backing CPDF_Form content streams dirty so the
// next page content generation re-serializes the Form XObject in place.
FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_FormObjMarkDirty(FPDF_PAGEOBJECT form_object);

// Copies the exact vector/text clip path from |src_object| onto |dst_object|
// without flattening curves.
FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_PageObjCopyClipPath(FPDF_PAGEOBJECT dst_object,
                              FPDF_PAGEOBJECT src_object);

// Clones |text_object| into a detached FPDF_PAGEOBJECT associated with
// |document|, preserving font, size, Tc/Tw spacing, render mode, colors,
// graphics state, clip path, and matrix. Caller owns the returned object until
// inserted into a page/form or destroyed via FPDFPageObj_Destroy().
FPDF_EXPORT FPDF_PAGEOBJECT FPDF_CALLCONV
EPDFBaidu_TextObjClone(FPDF_DOCUMENT document, FPDF_PAGEOBJECT text_object);

// Reads character spacing (Tc) and word spacing (Tw) of |text_object|.
FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_TextObjGetSpacing(FPDF_PAGEOBJECT text_object,
                            float* out_char_space,
                            float* out_word_space);

// Updates character spacing (Tc) and word spacing (Tw) on |text_object| and
// marks it dirty.
FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_TextObjSetSpacing(FPDF_PAGEOBJECT text_object,
                            float char_space,
                            float word_space);

// Returns TRUE if every character in UTF-16 |text| can be cleanly encoded by
// |font| and round-trips through its Unicode map without mutating any page.
FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_FontCanEncodeText(FPDF_FONT font, FPDF_WIDESTRING text);

// Returns TRUE if |font| has a valid non-.notdef glyph for |code_point|.
FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_FontHasGlyph(FPDF_FONT font, uint32_t code_point);

// Returns TRUE if |font| is a Type3 font whose glyph for |char_code| draws
// nothing (neither bitmap nor form page objects).
FPDF_EXPORT FPDF_BOOL FPDF_CALLCONV
EPDFBaidu_FontIsType3EmptyGlyph(FPDF_FONT font, uint32_t char_code);

// Extracts the normalized 1-em glyph outline and horizontal advance directly
// from |font|'s embedded FreeType program (Type1/CFF/TrueType/OpenType/CID)
// for raw |char_code| as a UTF-8 JSON buffer:
// {"advance":<float>,"segments":[[type,x,y,close],...]}.
// Free with EPDF_FreeBuffer(). Returns NULL when unavailable.
FPDF_EXPORT void* FPDF_CALLCONV
EPDFBaidu_FontGetCharProgramOutlineToOwnedBuffer(FPDF_FONT font,
                                                 uint32_t char_code,
                                                 unsigned long* out_size);

// Extracts the normalized 1-em glyph outline and horizontal advance for
// Unicode |code_point| from registered font |font_id| directly via
// CFX_FontRegistry, without creating a scratch FPDF_DOCUMENT.
// Free with EPDF_FreeBuffer(). Returns NULL when unavailable.
FPDF_EXPORT void* FPDF_CALLCONV
EPDFBaidu_RegisteredFontGetGlyphOutlineToOwnedBuffer(uint32_t font_id,
                                                     uint32_t code_point,
                                                     unsigned long* out_size);

#ifdef __cplusplus
}  // extern "C"
#endif  // __cplusplus

#endif  // PUBLIC_EPDF_BAIDU_EDIT_H_
