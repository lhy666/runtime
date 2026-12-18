// Copyright 2026 CloudPDF LTD
// SPDX-License-Identifier: Apache-2.0

#include "core/fpdfapi/page/cpdf_decodedimagestore.h"

#include <iterator>
#include <tuple>
#include <utility>

#include "core/fpdfapi/page/cpdf_image.h"
#include "core/fpdfapi/parser/cpdf_array.h"
#include "core/fpdfapi/parser/cpdf_dictionary.h"
#include "core/fpdfapi/parser/cpdf_stream.h"
#include "core/fxcrt/check.h"
#include "core/fxcrt/epdf_tls.h"
#include "core/fxcrt/fx_stream.h"
#include "core/fxge/dib/cfx_dibbase.h"

namespace {

// One store per PDFium instance: per thread in thread-confined builds, whose
// handles never cross threads.
EPDF_TLS CPDF_DecodedImageStore* g_decoded_image_store = nullptr;

size_t SizeOf(const CPDF_DecodedImageStore::Decoded& decoded) {
  size_t bytes = decoded.bitmap->GetEstimatedImageMemoryBurden();
  if (decoded.mask) {
    bytes += decoded.mask->GetEstimatedImageMemoryBurden();
  }
  return bytes;
}

}  // namespace

struct CPDF_DecodedImageStore::Entry {
  Entry(const Key& key,
        const Decoded& decoded,
        std::optional<uint8_t> levels_skipped,
        size_t bytes)
      : key(key),
        decoded(decoded),
        levels_skipped(levels_skipped),
        bytes(bytes) {}

  const Key key;
  const Decoded decoded;
  const std::optional<uint8_t> levels_skipped;
  const size_t bytes;
};

CPDF_DecodedImageStore::Key::Key(
    RetainPtr<const CPDF_Stream> stream,
    const CPDF_Document* document,
    RetainPtr<const CPDF_Dictionary> page_resources,
    CPDF_ColorSpace::Family family,
    bool load_mask)
    : stream_(std::move(stream)),
      page_resources_(std::move(page_resources)),
      document_(reinterpret_cast<uintptr_t>(document)),
      family_(family),
      load_mask_(load_mask) {}

CPDF_DecodedImageStore::Key::Key(const Key& that) = default;

CPDF_DecodedImageStore::Key& CPDF_DecodedImageStore::Key::operator=(
    const Key& that) = default;

CPDF_DecodedImageStore::Key::~Key() = default;

bool CPDF_DecodedImageStore::Key::operator<(const Key& that) const {
  return std::tie(stream_, page_resources_, document_, family_, load_mask_) <
         std::tie(that.stream_, that.page_resources_, that.document_,
                  that.family_, that.load_mask_);
}

CPDF_DecodedImageStore::Decoded::Decoded() = default;

CPDF_DecodedImageStore::Decoded::Decoded(const Decoded& that) = default;

CPDF_DecodedImageStore::Decoded::~Decoded() = default;

// static
void CPDF_DecodedImageStore::Create() {
  CHECK(!g_decoded_image_store);
  g_decoded_image_store = new CPDF_DecodedImageStore();
}

// static
void CPDF_DecodedImageStore::Destroy() {
  delete g_decoded_image_store;
  g_decoded_image_store = nullptr;
}

// static
CPDF_DecodedImageStore* CPDF_DecodedImageStore::Get() {
  return g_decoded_image_store;
}

// static
std::optional<CPDF_DecodedImageStore::Key> CPDF_DecodedImageStore::KeyFor(
    const CPDF_Image& image,
    const CPDF_Dictionary* page_resources,
    CPDF_ColorSpace::Family family,
    bool load_mask) {
  CPDF_DecodedImageStore* store = Get();
  // An inline image is a new object each time its page is parsed, so it would
  // never be found again.
  if (!store || !store->budget_ || image.IsInline()) {
    return std::nullopt;
  }
  RetainPtr<const CPDF_Stream> stream = image.GetStream();
  if (!stream) {
    return std::nullopt;
  }
  return Key(std::move(stream), image.GetDocument(),
             pdfium::WrapRetain(page_resources), family, load_mask);
}

CPDF_DecodedImageStore::CPDF_DecodedImageStore() = default;

CPDF_DecodedImageStore::~CPDF_DecodedImageStore() = default;

void CPDF_DecodedImageStore::SetBudget(size_t bytes) {
  budget_ = bytes;
  EvictTo(budget_);
}

std::optional<CPDF_DecodedImageStore::Decoded> CPDF_DecodedImageStore::Find(
    const Key& key,
    uint8_t levels_to_skip) {
  auto it = index_.find(Slot(key, std::nullopt));
  if (it == index_.end()) {
    it = index_.find(Slot(key, levels_to_skip));
  }
  // EmbedPDF(baidu-streaming-image-undo): reuse higher-resolution stored
  // mips (`s < levels_to_skip`) only for large file-backed / self-contained
  // FlateDecode image streams; keep exact level matching for DCT/JPX.
  if (it == index_.end() && levels_to_skip > 0) {
    const CPDF_Stream* stream = key.stream();
    bool allow_flate_mip_reuse = false;
    if (stream && stream->IsFileBased()) {
      RetainPtr<IFX_SeekableReadStream> view = stream->BackingView();
      const bool large_or_self_contained =
          (view && view->IsSelfContained()) ||
          stream->GetRawSize() > 4 * 1024 * 1024;
      if (large_or_self_contained) {
        RetainPtr<const CPDF_Dictionary> dict = stream->GetDict();
        RetainPtr<const CPDF_Object> filter_obj =
            dict ? dict->GetDirectObjectFor("Filter") : nullptr;
        ByteString filter_name;
        if (filter_obj) {
          if (const CPDF_Array* arr = filter_obj->AsArray();
              arr && arr->size() == 1) {
            filter_name = arr->GetByteStringAt(0);
          } else {
            filter_name = filter_obj->GetString();
          }
        }
        allow_flate_mip_reuse =
            (filter_name == "FlateDecode" || filter_name == "Fl");
      }
    }
    if (allow_flate_mip_reuse) {
      for (int s = static_cast<int>(levels_to_skip) - 1; s >= 0; --s) {
        it = index_.find(Slot(key, static_cast<uint8_t>(s)));
        if (it != index_.end()) {
          break;
        }
      }
    }
  }
  if (it == index_.end()) {
    return std::nullopt;
  }
  entries_.splice(entries_.begin(), entries_, it->second);
  return it->second->decoded;
}

void CPDF_DecodedImageStore::Insert(const Key& key,
                                    const Decoded& decoded,
                                    std::optional<uint8_t> levels_skipped) {
  CHECK(decoded.bitmap);
  const size_t bytes = SizeOf(decoded);
  if (!budget_ || bytes > budget_) {
    return;
  }
  const auto it = index_.find(Slot(key, levels_skipped));
  if (it != index_.end()) {
    Erase(it->second);
  }
  EvictTo(budget_ - bytes);
  entries_.emplace_front(key, decoded, levels_skipped, bytes);
  index_.emplace(Slot(key, levels_skipped), entries_.begin());
  bytes_ += bytes;
}

void CPDF_DecodedImageStore::DropDocument(const CPDF_Document* document) {
  const uintptr_t id = reinterpret_cast<uintptr_t>(document);
  for (auto it = entries_.begin(); it != entries_.end();) {
    auto next = std::next(it);
    if (it->key.document() == id) {
      Erase(it);
    }
    it = next;
  }
}

void CPDF_DecodedImageStore::DropStream(const CPDF_Stream* stream) {
  for (auto it = entries_.begin(); it != entries_.end();) {
    auto next = std::next(it);
    if (it->key.stream() == stream) {
      Erase(it);
    }
    it = next;
  }
}

void CPDF_DecodedImageStore::EvictTo(size_t bytes) {
  while (bytes_ > bytes) {
    Erase(std::prev(entries_.end()));
  }
}

void CPDF_DecodedImageStore::Erase(EntryList::iterator it) {
  bytes_ -= it->bytes;
  index_.erase(Slot(it->key, it->levels_skipped));
  entries_.erase(it);
}
