#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

#include "services/kapp_abi.h"

namespace kapp_kres {

constexpr size_t kMaxAssets = 160u;
constexpr size_t kMaxIdLen = 48u;
constexpr size_t kMaxAssetBytes = 512u * 1024u;

class ArtCache {
 public:
  void init(const KamiAppAbiV1* abi) {
    releaseAll();
    abi_ = abi;
  }

  void releaseAll() {
    if (abi_ && abi_->kres_release) {
      for (size_t i = 0; i < count_; ++i) {
        if (slots_[i].id[0]) {
          abi_->kres_release(slots_[i].id);
        }
        slots_[i] = {};
      }
    } else {
      for (size_t i = 0; i < count_; ++i) {
        slots_[i] = {};
      }
    }
    count_ = 0;
  }

  bool available() const {
    return abi_ && abi_->kres_available && abi_->kres_available();
  }

  size_t loadedCount() const { return count_; }

  const uint8_t* loadBlob(const char* id,
                          size_t minBytes,
                          size_t maxBytes,
                          size_t* outSize = nullptr) {
    if (outSize) *outSize = 0;
    if (!abi_ || !abi_->kres_load || !id || !id[0]) return nullptr;
    const size_t idLen = strlen(id);
    if (idLen == 0 || idLen >= kMaxIdLen) return nullptr;
    if (maxBytes == 0 || maxBytes > kMaxAssetBytes || minBytes > maxBytes) return nullptr;

    for (size_t i = 0; i < count_; ++i) {
      if (strcmp(slots_[i].id, id) == 0) {
        if (slots_[i].size < minBytes || slots_[i].size > maxBytes) return nullptr;
        if (outSize) *outSize = slots_[i].size;
        return slots_[i].data;
      }
    }

    if (count_ >= kMaxAssets) return nullptr;

    size_t sz = 0;
    const uint8_t* ptr = abi_->kres_load(id, &sz);
    if (!ptr || sz < minBytes || sz > maxBytes || sz > kMaxAssetBytes) {
      if (ptr && abi_->kres_release) abi_->kres_release(id);
      return nullptr;
    }

    Slot& s = slots_[count_++];
    memcpy(s.id, id, idLen + 1u);
    s.data = ptr;
    s.size = sz;
    if (outSize) *outSize = sz;
    return ptr;
  }

  const uint8_t* loadBytes(const char* id, size_t expectedBytes) {
    if (expectedBytes == 0) return nullptr;
    return loadBlob(id, expectedBytes, expectedBytes, nullptr);
  }

  const uint8_t* loadU8(const char* id, size_t expectedElements) {
    return loadBytes(id, expectedElements);
  }

  const int8_t* loadI8(const char* id, size_t expectedElements) {
    return reinterpret_cast<const int8_t*>(loadBytes(id, expectedElements));
  }

  const uint16_t* loadU16(const char* id, size_t expectedElements) {
    if (expectedElements > kMaxAssetBytes / sizeof(uint16_t)) return nullptr;
    const uint8_t* p = loadBytes(id, expectedElements * sizeof(uint16_t));
    if (!p || (reinterpret_cast<uintptr_t>(p) & 1u) != 0u) return nullptr;
    return reinterpret_cast<const uint16_t*>(p);
  }

 private:
  struct Slot {
    char id[kMaxIdLen] = {};
    const uint8_t* data = nullptr;
    size_t size = 0;
  };

  const KamiAppAbiV1* abi_ = nullptr;
  Slot slots_[kMaxAssets] = {};
  size_t count_ = 0;
};

}  // namespace kapp_kres
