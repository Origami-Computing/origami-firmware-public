#include "core/kres.h"

#include <stdlib.h>
#include <string.h>

#ifdef ARDUINO
#include <Arduino.h>
#include <esp_attr.h>
#include <esp_heap_caps.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include "hal/hal_sd.h"
#endif

namespace core {
namespace kres {

namespace {

constexpr size_t kCacheSlots = 256;
constexpr size_t kDefaultCacheBudget = 1536u * 1024u;  // 1.5 MiB PSRAM cache budget

struct Entry {
  uint64_t idHash = 0;
  uint32_t offset = 0;
  uint32_t rawSize = 0;
  uint32_t flags = 0;
  uint32_t crc32 = 0;
};

struct CacheSlot {
  uint64_t idHash = 0;
  uint8_t* data = nullptr;
  size_t size = 0;
  uint32_t flags = 0;
  uint32_t refCount = 0;
  uint32_t lastUse = 0;
};

enum class BackendKind : uint8_t {
  None = 0,
  Custom,
  SdFile,
  PosixFile,
};

BackendKind s_backend = BackendKind::None;
Source s_customSource{};
size_t s_packSize = 0;
Entry* s_entries = nullptr;
uint32_t s_entryCount = 0;
#ifdef ARDUINO
EXT_RAM_BSS_ATTR CacheSlot s_cache[kCacheSlots];
#else
CacheSlot s_cache[kCacheSlots]{};
#endif
size_t s_cachedBytes = 0;
uint32_t s_useClock = 1;

#ifdef ARDUINO
constexpr uint32_t kProbeRetryMs = 2000u;
bool s_probedOnce = false;
bool s_lastSdMounted = false;
uint32_t s_lastProbeMs = 0;
char s_filePath[64] = {};
#endif

inline uint32_t readLe32(const uint8_t* p) {
  return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

inline uint64_t readLe64(const uint8_t* p) {
  return uint64_t(readLe32(p)) | (uint64_t(readLe32(p + 4)) << 32);
}

void* allocPsram(size_t bytes) {
  if (!bytes) return nullptr;
#ifdef ARDUINO
  void* p = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (p) return p;
  return heap_caps_malloc(bytes, MALLOC_CAP_8BIT);
#else
  return malloc(bytes);
#endif
}

void freePsram(void* p) {
  if (!p) return;
#ifdef ARDUINO
  heap_caps_free(p);
#else
  free(p);
#endif
}

bool readBackend(size_t offset, uint8_t* dst, size_t len) {
  if (len == 0) return true;
  if (!dst || offset > s_packSize || len > s_packSize - offset) return false;
  switch (s_backend) {
    case BackendKind::Custom:
      return s_customSource.readFn && s_customSource.readFn(s_customSource.ctx, offset, dst, len);
#ifdef ARDUINO
    case BackendKind::SdFile: {
      if (!hal::sd::mounted()) return false;
      hal::sd::StreamReader reader{};
      if (!hal::sd::openStream(s_filePath, &reader)) return false;
      bool ok = reader.size == s_packSize && hal::sd::seekStream(&reader, offset);
      size_t got = 0;
      while (ok && got < len) {
        const size_t chunk = (len - got) > 4096u ? 4096u : (len - got);
        const size_t n = hal::sd::readStream(&reader, dst + got, chunk);
        if (n == 0) {
          ok = false;
          break;
        }
        got += n;
      }
      hal::sd::closeStream(&reader);
      return ok && got == len;
    }
    case BackendKind::PosixFile: {
      const int fd = ::open(s_filePath, O_RDONLY);
      if (fd < 0) return false;
      bool ok = ::lseek(fd, static_cast<off_t>(offset), SEEK_SET) == static_cast<off_t>(offset);
      size_t got = 0;
      while (ok && got < len) {
        const size_t chunk = (len - got) > 4096u ? 4096u : (len - got);
        const ssize_t n = ::read(fd, dst + got, chunk);
        if (n <= 0) {
          ok = false;
          break;
        }
        got += static_cast<size_t>(n);
      }
      ::close(fd);
      return ok && got == len;
    }
#endif
    default:
      return false;
  }
}

void clearCacheAll() {
  for (size_t i = 0; i < kCacheSlots; ++i) {
    if (s_cache[i].data) {
      freePsram(s_cache[i].data);
      s_cache[i] = CacheSlot{};
    }
  }
  s_cachedBytes = 0;
}

void clearMountState() {
  clearCacheAll();
  if (s_entries) {
    freePsram(s_entries);
    s_entries = nullptr;
  }
  s_entryCount = 0;
  s_packSize = 0;
  s_backend = BackendKind::None;
  s_customSource = Source{};
}

bool parseDirectory() {
  if (s_packSize < kHeaderBytes) return false;
  uint8_t hdr[kHeaderBytes];
  if (!readBackend(0, hdr, sizeof(hdr))) return false;
  if (memcmp(hdr, "KRES", 4) != 0) return false;

  const uint32_t version = readLe32(hdr + 4);
  const uint32_t count = readLe32(hdr + 8);
  const uint32_t dirCrc = readLe32(hdr + 16);
  const uint32_t totalSize = readLe32(hdr + 20);

  if (version != kVersion || count > kMaxEntries) return false;
  if (totalSize != s_packSize) return false;

  const size_t dirBytes = size_t(count) * kEntryBytes;
  if (dirBytes > s_packSize - kHeaderBytes) return false;
  const size_t dataStart = kHeaderBytes + dirBytes;

  if (count == 0) {
    if (dirCrc != crc32(nullptr, 0)) return false;
    s_entryCount = 0;
    return true;
  }

  auto* rawDir = static_cast<uint8_t*>(allocPsram(dirBytes));
  if (!rawDir) return false;
  if (!readBackend(kHeaderBytes, rawDir, dirBytes)) {
    freePsram(rawDir);
    return false;
  }
  if (crc32(rawDir, dirBytes) != dirCrc) {
    freePsram(rawDir);
    return false;
  }

  auto* entries = static_cast<Entry*>(allocPsram(size_t(count) * sizeof(Entry)));
  if (!entries) {
    freePsram(rawDir);
    return false;
  }

  bool ok = true;
  for (uint32_t i = 0; i < count; ++i) {
    const uint8_t* p = rawDir + size_t(i) * kEntryBytes;
    Entry& e = entries[i];
    e.idHash = readLe64(p + 0);
    e.offset = readLe32(p + 8);
    e.rawSize = readLe32(p + 12);
    e.flags = readLe32(p + 16);
    e.crc32 = readLe32(p + 20);

    // Directory must be strictly sorted ascending by idHash for binary search.
    if (i > 0 && e.idHash <= entries[i - 1].idHash) {
      ok = false;
      break;
    }
    if (e.rawSize == 0 || e.rawSize > kMaxAssetBytes) {
      ok = false;
      break;
    }
    if (e.offset < dataStart || e.offset > s_packSize || e.rawSize > s_packSize - e.offset) {
      ok = false;
      break;
    }
  }
  freePsram(rawDir);
  if (!ok) {
    freePsram(entries);
    return false;
  }

  s_entries = entries;
  s_entryCount = count;
  return true;
}

const Entry* findEntry(uint64_t idHash) {
  if (!s_entries || s_entryCount == 0) return nullptr;
  uint32_t lo = 0;
  uint32_t hi = s_entryCount;
  while (lo < hi) {
    const uint32_t mid = lo + (hi - lo) / 2;
    const uint64_t h = s_entries[mid].idHash;
    if (h == idHash) return &s_entries[mid];
    if (h < idHash) lo = mid + 1;
    else hi = mid;
  }
  return nullptr;
}

CacheSlot* findSlot(uint64_t idHash) {
  for (size_t i = 0; i < kCacheSlots; ++i) {
    if (s_cache[i].data && s_cache[i].idHash == idHash) return &s_cache[i];
  }
  return nullptr;
}

bool evictOneLru() {
  int victim = -1;
  uint32_t oldest = 0xFFFFFFFFu;
  for (size_t i = 0; i < kCacheSlots; ++i) {
    if (s_cache[i].data && s_cache[i].refCount == 0 && s_cache[i].lastUse <= oldest) {
      oldest = s_cache[i].lastUse;
      victim = static_cast<int>(i);
    }
  }
  if (victim < 0) return false;
  freePsram(s_cache[victim].data);
  if (s_cachedBytes >= s_cache[victim].size) s_cachedBytes -= s_cache[victim].size;
  else s_cachedBytes = 0;
  s_cache[victim] = CacheSlot{};
  return true;
}

CacheSlot* allocateSlot(size_t neededBytes) {
  while (s_cachedBytes + neededBytes > kDefaultCacheBudget) {
    if (!evictOneLru()) break;
  }
  for (size_t i = 0; i < kCacheSlots; ++i) {
    if (!s_cache[i].data) return &s_cache[i];
  }
  if (!evictOneLru()) return nullptr;
  for (size_t i = 0; i < kCacheSlots; ++i) {
    if (!s_cache[i].data) return &s_cache[i];
  }
  return nullptr;
}

AssetView loadInternal(uint64_t idHash, bool incrementRef) {
  if (!available()) return AssetView{};
  if (CacheSlot* hit = findSlot(idHash)) {
    hit->lastUse = ++s_useClock;
    if (incrementRef) ++hit->refCount;
    return AssetView{hit->data, hit->size, hit->flags};
  }
  const Entry* entry = findEntry(idHash);
  if (!entry) return AssetView{};

  auto* buf = static_cast<uint8_t*>(allocPsram(entry->rawSize));
  if (!buf) {
    trimCache(0);
    buf = static_cast<uint8_t*>(allocPsram(entry->rawSize));
    if (!buf) return AssetView{};
  }
  if (!readBackend(entry->offset, buf, entry->rawSize)) {
    freePsram(buf);
    return AssetView{};
  }
  if (crc32(buf, entry->rawSize) != entry->crc32) {
    freePsram(buf);
    return AssetView{};
  }

  CacheSlot* slot = allocateSlot(entry->rawSize);
  if (!slot) {
    freePsram(buf);
    return AssetView{};
  }
  slot->idHash = entry->idHash;
  slot->data = buf;
  slot->size = entry->rawSize;
  slot->flags = entry->flags;
  slot->refCount = incrementRef ? 1u : 0u;
  slot->lastUse = ++s_useClock;
  s_cachedBytes += entry->rawSize;
  return AssetView{slot->data, slot->size, slot->flags};
}

}  // namespace

uint32_t crc32(const uint8_t* data, size_t len, uint32_t seed) {
  // Compact 16-entry nibble table (64 bytes .rodata), exact IEEE 802.3 CRC32.
  static constexpr uint32_t kNibble[16] = {
      0x00000000u, 0x1DB71064u, 0x3B6E20C8u, 0x26D930ACu,
      0x76DC4190u, 0x6B6B51F4u, 0x4DB26158u, 0x5005713Cu,
      0xEDB88320u, 0xF00F9344u, 0xD6D6A3E8u, 0xCB61B38Cu,
      0x9B64C2B0u, 0x86D3D2D4u, 0xA00AE278u, 0xBDBDF21Cu,
  };
  uint32_t c = ~seed;
  if (data) {
    for (size_t i = 0; i < len; ++i) {
      c ^= data[i];
      c = (c >> 4) ^ kNibble[c & 0x0Fu];
      c = (c >> 4) ^ kNibble[c & 0x0Fu];
    }
  }
  return ~c;
}

bool mountSource(const Source& src) {
  clearMountState();
  if (!src.sizeFn || !src.readFn) return false;
  const size_t total = src.sizeFn(src.ctx);
  if (total < kHeaderBytes) return false;
  s_backend = BackendKind::Custom;
  s_customSource = src;
  s_packSize = total;
  if (!parseDirectory()) {
    clearMountState();
    return false;
  }
  return true;
}

bool mountDefault() {
#ifdef ARDUINO
  s_probedOnce = true;
  s_lastProbeMs = millis();
  s_lastSdMounted = hal::sd::mounted();

  // 1. Prefer SD pack at /kami/assets.kres when SD is mounted.
  if (s_lastSdMounted) {
    size_t bytes = 0;
    uint32_t mod = 0;
    if (hal::sd::fileInfo(kDefaultSdPath, bytes, mod) && bytes >= kHeaderBytes) {
      clearMountState();
      strncpy(s_filePath, kDefaultSdPath, sizeof(s_filePath) - 1);
      s_filePath[sizeof(s_filePath) - 1] = '\0';
      s_backend = BackendKind::SdFile;
      s_packSize = bytes;
      if (parseDirectory()) return true;
      clearMountState();
    }
  }

  // 2. Fallback to flash customapps LittleFS pack at /customapps/assets.kres.
  struct stat st{};
  if (::stat(kDefaultFlashPath, &st) == 0 && S_ISREG(st.st_mode) &&
      st.st_size >= static_cast<off_t>(kHeaderBytes)) {
    clearMountState();
    strncpy(s_filePath, kDefaultFlashPath, sizeof(s_filePath) - 1);
    s_filePath[sizeof(s_filePath) - 1] = '\0';
    s_backend = BackendKind::PosixFile;
    s_packSize = static_cast<size_t>(st.st_size);
    if (parseDirectory()) return true;
    clearMountState();
  }
  return false;
#else
  return s_backend != BackendKind::None;
#endif
}

void unmount() {
  clearMountState();
#ifdef ARDUINO
  s_probedOnce = false;
  s_filePath[0] = '\0';
#endif
}

bool available() {
  if (s_backend != BackendKind::None) {
#ifdef ARDUINO
    if (s_backend == BackendKind::SdFile && !hal::sd::mounted()) {
      clearMountState();
      return false;
    }
#endif
    return true;
  }
#ifdef ARDUINO
  const bool sdNow = hal::sd::mounted();
  const uint32_t now = millis();
  if (!s_probedOnce || (sdNow && !s_lastSdMounted) || (now - s_lastProbeMs >= kProbeRetryMs)) {
    return mountDefault();
  }
#endif
  return false;
}

uint32_t entryCount() {
  return available() ? s_entryCount : 0;
}

bool exists(uint64_t idHash) {
  return available() && findEntry(idHash) != nullptr;
}

bool exists(const char* id) {
  return id && exists(hashId(id));
}

AssetView acquire(uint64_t idHash) {
  return loadInternal(idHash, true);
}

AssetView acquire(const char* id) {
  return id ? loadInternal(hashId(id), true) : AssetView{};
}

void release(uint64_t idHash) {
  if (CacheSlot* slot = findSlot(idHash)) {
    if (slot->refCount > 0) --slot->refCount;
  }
}

void release(const char* id) {
  if (id) release(hashId(id));
}

AssetView load(uint64_t idHash) {
  return loadInternal(idHash, false);
}

AssetView load(const char* id) {
  return id ? loadInternal(hashId(id), false) : AssetView{};
}

void trimCache(size_t maxRetainedBytes) {
  while (s_cachedBytes > maxRetainedBytes) {
    if (!evictOneLru()) break;
  }
}

size_t cachedBytes() {
  return s_cachedBytes;
}

}  // namespace kres
}  // namespace core
